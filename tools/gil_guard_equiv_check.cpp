// ============================================================================
//  gil_guard_equiv_check.cpp —— `Core/GilGuard.h` 的行为对照实验
// ----------------------------------------------------------------------------
//  【被测真身】application/Core/GilGuard.h（**同源 include**，不是拷贝）。
//
//  【场景复刻】解释器 `Py_Initialize()` 后主线程立即 `PyEval_SaveThread()`
//      —— 这正是 Vector 运行期的状态（`PythonRuntime::startUp` 同款），也是
//      `CallbackManager::onStartGame`（网络回调线程）与 `HostMain::Dispatch`
//      （main 线程）所看到的局面：解释器活着，但**当前线程不持 GIL**。
//
//  【判据】在这样一个「不持 GIL 的子线程」里执行真身 `PluginManager::LoadPlugin`
//      前两步真正会碰的 CPython 动作：
//        (1) `PyImport_ImportModule("sys")`   ← 真身 `InsertSysPathFront`
//        (2) `PyDict_New` + `Py_CompileString` ← 真身 `LoadPluginRedirect`
//          • GilGuard 生效 ⇒ 全部成功，退出码 0；
//          • GilGuard 失效 ⇒ 命中 `PyThreadState_GET()`（tstate 为 NULL）而崩溃，
//            子进程以非 0 退出 —— 即线上「ResourcePackClientResponse(Completed)
//            之后、onStartGame 尾部 load_all_plugins 处闪退」的复现。
//
//  【阳性对照】由 tools/gil_guard_equiv_test.sh 从本目录的真身头文件自动生成：
//      把 `PyGILState_Ensure()` 换成不取锁的等价语句，其余一字不动。
// ============================================================================

#include <Python.h>

#include <cstdio>
#include <thread>

#include "Core/GilGuard.h"   // ← 被测真身（同源 include）

namespace {

int g_fail = 0;

// 子线程体：模拟 `PluginManager::LoadPlugin` 从非 Python 线程进入的第一批动作。
void WorkerFromNativeThread() {
    PluginManager::GilGuard gil;      // ← 被测：这里必须真正拿到 GIL

    // (1) 真身 `InsertSysPathFront`：PyImport_ImportModule("sys")。
    PyObject* sys = PyImport_ImportModule("sys");
    if (!sys) {
        std::printf("[FAIL] PyImport_ImportModule(\"sys\") returned NULL\n");
        PyErr_Print();
        g_fail = 1;
        return;
    }
    Py_DECREF(sys);

    // (2) 真身 `LoadPluginRedirect`：PyDict_New + Py_CompileString。
    PyObject* globals = PyDict_New();
    if (!globals) {
        std::printf("[FAIL] PyDict_New returned NULL\n");
        g_fail = 1;
        return;
    }
    PyObject* code = Py_CompileString("_g = 1\n", "<gil_equiv>", Py_file_input);
    if (!code) {
        std::printf("[FAIL] Py_CompileString returned NULL\n");
        PyErr_Print();
        Py_DECREF(globals);
        g_fail = 1;
        return;
    }
    Py_DECREF(code);
    Py_DECREF(globals);

    // (3) 行为断言：GilGuard 生效时，作用域内必须真的是「持锁」状态。
    if (!gil.active()) {
        std::printf("[FAIL] GilGuard did not acquire (interpreter is initialized)\n");
        g_fail = 1;
        return;
    }
    if (PyGILState_Check() != 1) {
        std::printf("[FAIL] GilGuard active but PyGILState_Check() == 0\n");
        g_fail = 1;
        return;
    }

    std::printf("[ OK ] CPython calls succeeded from a native (non-Python) thread\n");
}

// 场景 B：调用线程**已经**持 GIL（Python 栈，或外层已 Ensure 的线程）。
//         此时卫兵必须**跳过**，不得重复获取 —— 这是本模块嵌套调用
//         （LoadAllPlugins -> LoadPlugin、ReloadAllPlugins -> ReloadPlugin）的契约。
void CheckAlreadyHeld() {
    PluginManager::GilGuard gil;      // 主线程在 Py_Initialize 之后本就持 GIL
    if (gil.active()) {
        std::printf("[FAIL] thread already holds GIL, but GilGuard acquired again\n");
        g_fail = 1;
        return;
    }
    if (PyGILState_Check() != 1) {
        std::printf("[FAIL] thread should still hold the GIL here\n");
        g_fail = 1;
        return;
    }
    std::printf("[ OK ] already-holding thread: GilGuard correctly skipped (active=false)\n");
}

} // namespace

int main() {
    Py_Initialize();

    // 场景 B：主线程此刻（Py_Initialize 之后）本就持 GIL ⇒ 卫兵应跳过。
    CheckAlreadyHeld();

    // 复刻 Vector：初始化后立刻放开 GIL，使「回调线程」处于不持锁状态。
    PyThreadState* saved = PyEval_SaveThread();

    std::thread t(WorkerFromNativeThread);
    t.join();

    // 收尾：重新持锁后终结解释器（Py_Finalize 要求调用者持 GIL）。
    PyEval_RestoreThread(saved);
    Py_Finalize();

    if (g_fail) { std::printf("RESULT: FAIL\n"); return 1; }
    std::printf("RESULT: PASS\n");
    return 0;
}
