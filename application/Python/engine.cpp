// engine.cpp
#include <Python.h>
#include <unordered_map>
#include <cstdint>      // intptr_t（回调 id 用，避免 Win64 下 long 截断指针）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"
#include "Logger.h"
#include "StartupParams.h"       // Params::RequestExit：工作线程不直接退进程（见 StartupParams.h）
#include "StringSplitUtils.h"
#include "ConnectInstance.h"
#include "PacketCommon.h"
#include "ClientInstance.h"
#include "ConfigLoader.h"
#include "VectorUI.h"            // TaskBegin/TaskEnd/NotifyChat：UI 的 Idle/Busy/Portal 状态
#include "ErrorPython.h"         // SetApiError / ApiConnectionError（统一 API 异常）
#include "Py3Compat.h"
#include "engine_module_parts.h"   // 分文件注册接缝（engine_query.cpp 等）
#include "engine_internal.h"    // 共用内部辅助（SetNotReadyError / dict_set_item 等）
#include "py_tooldelta_shared.h"   // td_gen_uuid_36：命令响应 guid
#include "EventPresenceLogic.h"  // 事件存在性判定的纯逻辑层（第 100 轮，可独立对照编译）
#include "EventWorkerPool.h"     // 全局事件工作线程池（替代每 handler 一线程）
#include "InventoryTransaction.h"
#include "InventoryTransactionNormal.h"   // 改物品 NBT 后回写容器槽位（normal 事务）
#include "PlayerHotBar.h"        // 开容器前让服务端认为手持 0 号槽
#include "NeoLib.h"              // GetBlockRuntimeIDByBlockPos：点方块必须带真实 hash
#include "ContainerOpen.h"
#include "ContainerClose.h"
#include "InventoryContent.h"
#include "BlockActorData.h"
#include "BlockDataStore.h"
#include "SubChunkClient.h"
#include <json/json.h>
#include <cmath>
#include <map>
#include <string>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <atomic>
#include <set>
#include <tuple>
#include <vector>
#include "PyProtocolReplay.h"    // ReplayPythonProtocolEvents（建连重放协议监听）

// JSON -> Python 桥（跨模块共享，见 py_json_bridge.h）。
// ToolDelta 兼容 API（sendcmd / getScore / getPos ...）已迁到 tooldelta 模块
// （py_tooldelta_game_utils.cpp）—— engine 只保留宿主自身能力 + 原生按键模拟。
#include "py_json_bridge.h"

extern ClientInstance* g_client_instance;

// 安全取连接实例：disconnect() 会把 g_client_instance 置 nullptr，之后调用不判空

#ifdef Linker_NtUniSdk
#include "NtUniSdkBase.h"
#include "MPayDelegate.h"

extern NtUniSDK::INtUniSdkGamerInterface* ctx;
std::string str;
#endif // !Linker_NtUniSdk

// 事件工作线程 —— 已改为共享线程池（EventWorkerPool.h）
// 工作线程**（ABBA 死锁），故不做 join。
class EventHandlerWorker {
public:
    EventHandlerWorker() : m_refs(1) {
        // 任务走共享池，本对象不持线程 → m_refs 只需 1（由 owner 持有）。
        // 不能沿用 m_refs(2) + 构造里 fetch_sub(1)：减到 0 会 delete this，
        // 而此时对象尚未构造完成。
    }
    // 返回 false 表示任务未被接受（池队列满且等待超时，或进程收尾中）。
    // 调用方必须回滚任务携带的 PyObject* 引用 —— 失败路径不会调用 task。
    bool submit(std::function<void()> task) {
        return EventWorkerPool::instance().submit(std::move(task));
    }
    void releaseOwner() {
        if (m_refs.fetch_sub(1) == 1) delete this;
    }
private:
    std::atomic<int> m_refs;
};

namespace {
// UiTaskScope —— 新版在 trigger_event 里用它统计「派发中的事件数」，供 VectorUI 区分
// ⚠ 适配说明：新版是同步派发（trigger_event 内部直接跑 Python 回调），所以把本作用域
struct UiTaskScope {
    UiTaskScope() { VectorUI::TaskBegin(); }
    ~UiTaskScope() { VectorUI::TaskEnd(); }
};
} // namespace

// 异步事件任务：在工作线程中获取 GIL 后调用 Python 回调。
// submit 时（持 GIL）对 callback/args_array 各 INCREF 一次，operator() 执行后 DECREF 平衡；
// PyTuple_SetItem 窃取 args_array 的那次引用由 Py_DECREF(arg_tuple) 归还。
struct EventTask {
    PyObject* callback;
    PyObject* args_array;
    EventTask(PyObject* cb, PyObject* args) : callback(cb), args_array(args) {}
    void operator()() {
        UiTaskScope ui_task_scope;   // 覆盖本次回调执行的全程（Idle/Busy/Portal）
        PyGILState_STATE gstate = PyGILState_Ensure();
        PyObject* arg_tuple = PyTuple_New(1);
        // PyTuple_New 在内存不足时返回 NULL。必须判空：
        // 紧接着的 PyTuple_SetItem 不接受 NULL tuple（会直接崩），
        // 而 args_array/callback 的引用在此路径上也必须归还，否则泄漏。
        if (!arg_tuple) {
            PyErr_NoMemory();
            Py_DECREF(args_array);
            Py_DECREF(callback);
            PyGILState_Release(gstate);
            return;
        }
        // SetItem 窃取提交时 INCREF 的 args_array 引用
        PyTuple_SetItem(arg_tuple, 0, args_array);
        PyObject* result = NULL;
        try {
            result = PyObject_CallObject(callback, arg_tuple);
        }
        catch (...) {
            Logger::getInstance().log(LOG_ERROR, "[Engine] python call object error.");
            PyErr_Print();
        }
        Py_DECREF(arg_tuple);
        if (result == NULL) {
            PyErr_Print();
        }
        else {
            Py_DECREF(result);
        }
        Py_DECREF(callback);
        PyGILState_Release(gstate);
    }
};

typedef struct {
    PyObject* callback;
    char* event_name;
    bool is_kernel_event;
    EventHandlerWorker* worker;
} EventHandler;

static EventHandler* event_handlers = NULL;
static int handler_count = 0;
static int handler_capacity = 0;

// 处理表版本号 —— trigger_event 是最热的事件入口（每 tick / 每实体 / 每协议包），按名字线性
// ⚠️ 缓存有效性除「指针相同 + 版本未变」外，**还必须比对事件名内容**。
static std::atomic<uint64_t> handler_table_version{1};   // 表每次变更 +1

// thread_local：trigger_event 会从接收线程、工作线程、Python 线程并发调用，避免加锁。
static thread_local EventPresenceLogic::Cache t_presence;

// 处理器表已变更时调用，使所有线程的存在性缓存失效。
static inline void bump_handler_table_version() {
    // release：保证注册/注销对表内容的写入，对随后 acquire 读到新版本的线程可见。
    handler_table_version.fetch_add(1, std::memory_order_release);
}

// 判断事件名是否有已注册处理器。命中 thread_local 缓存时零扫描。
// ⚠ 必须持 GIL 调用：未命中缓存时要读 handler_count / event_handlers（非原子，
//   只由持 GIL 的注册路径改写）。
static bool has_handlers_for(const char* event_name) {
    // 命中条件：同一线程、同一指针、表未变更、**且名字内容一致**。
    // 前三条是快速路径（字面量调用点走到这里只做几次比较），最后一条内容比对
    // 兜住「指针被复用」的情形。
    const uint64_t ver = handler_table_version.load(std::memory_order_acquire);
    if (EventPresenceLogic::CacheValid(t_presence, event_name, ver)) {
        return t_presence.present;
    }
    bool found = false;
    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].event_name && strcmp(event_handlers[i].event_name, event_name) == 0) {
            found = true;
            break;
        }
    }
    EventPresenceLogic::Store(t_presence, event_name, ver, found);
    return found;
}

// 原理：has_handlers_for() 已把「该事件有无处理器」的结论连同**得出结论时的表版本号**
// ⚠ 只做「否定」判定。返回 false 时调用方必须回到「取 GIL + engine_has_handlers」
extern "C" bool engine_no_handlers_fast(const char* event_name) {
    // 判定全部走纯逻辑层：版本相同才认缓存，结论必须是「无监听者」才放行跳过。
    return EventPresenceLogic::NoHandlersFast(
        t_presence, event_name,
        handler_table_version.load(std::memory_order_acquire));
}

// 供 engine_wrapper.h 在**持 GIL** 的前提下做「这个事件有没有监听者」的判定，
// ⚠ 必须持 GIL 调用：未命中 thread_local 缓存时本函数会读 handler_count /
extern "C" bool engine_submit_event_task(std::function<void()> fn) {
    try {
        return EventWorkerPool::instance().submit(std::move(fn), false, 0);
    }
    catch (...) {
        return false;
    }
}
extern "C" bool engine_has_handlers(const char* event_name) {
    if (!event_name) {
        return false;
    }
    return has_handlers_for(event_name);
}

static bool are_callables_equal(PyObject* callback1, PyObject* callback2) {
    if (callback1 == callback2) {
        return true;
    }

    if (PyFunction_Check(callback1) && PyFunction_Check(callback2)) {
        PyObject* name1 = PyObject_GetAttrString(callback1, "__name__");
        PyObject* name2 = PyObject_GetAttrString(callback2, "__name__");

        PyObject* code1 = PyObject_GetAttrString(callback1, "__code__");
        PyObject* code2 = PyObject_GetAttrString(callback2, "__code__");

        bool equal = false;
        if (name1 && name2 && code1 && code2) {
            if (PyObject_RichCompareBool(name1, name2, Py_EQ) == 1) {
                PyObject* filename1 = PyObject_GetAttrString(code1, "co_filename");
                PyObject* filename2 = PyObject_GetAttrString(code2, "co_filename");
                PyObject* firstlineno1 = PyObject_GetAttrString(code1, "co_firstlineno");
                PyObject* firstlineno2 = PyObject_GetAttrString(code2, "co_firstlineno");

                if (filename1 && filename2 && firstlineno1 && firstlineno2) {
                    equal = (PyObject_RichCompareBool(filename1, filename2, Py_EQ) == 1) &&
                        (PyObject_RichCompareBool(firstlineno1, firstlineno2, Py_EQ) == 1);
                }

                Py_XDECREF(filename1);
                Py_XDECREF(filename2);
                Py_XDECREF(firstlineno1);
                Py_XDECREF(firstlineno2);
            }
        }

        Py_XDECREF(name1);
        Py_XDECREF(name2);
        Py_XDECREF(code1);
        Py_XDECREF(code2);

        // ⚠ 任一次 GetAttrString 失败都会在 PyErr 上留下一个异常。
        if (PyErr_Occurred()) PyErr_Clear();
        return equal;
    }

    return false;
}

static int check_function_accepts_args(PyObject* callback) {
    PyObject* func_code = PyObject_GetAttrString(callback, "__code__");
    if (!func_code) {
        return 0;
    }

    PyObject* co_argcount = PyObject_GetAttrString(func_code, "co_argcount");
    if (!co_argcount) {
        Py_DECREF(func_code);
        return 0;
    }

    int argcount = PyLong_AsLong(co_argcount);
    Py_DECREF(co_argcount);
    Py_DECREF(func_code);

    return argcount >= 1;
}

static PyObject* engine_register(PyObject* self, PyObject* args) {
    PyObject* callback;
    char* event_name;

    if (!PyArg_ParseTuple(args, "Os", &callback, &event_name)) {
        return NULL;
    }

    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError, "The first argument must be a callable object");
        return NULL;
    }

    if (!check_function_accepts_args(callback)) {
        PyErr_SetString(PyExc_TypeError, "The registered function must accept at least one argument.");
        return NULL;
    }

    // 注意：strdup 失败时上面的 event_handlers[i].event_name 保持为 NULL。
    // 后续所有 strcmp/free/日志都会解引用它，因此每条遍历路径都必须先判空。
    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].event_name &&
            strcmp(event_handlers[i].event_name, event_name) == 0) {
            if (are_callables_equal(callback, event_handlers[i].callback)) {
                if (Params::logger) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] Info: The same callback function has already been registered to the event '" + event_name + "', perform overwrite operation");

                // S49：先分配新名字，成功后才动槽位。原实现先 DECREF 旧回调、free 旧名，
                // 把新 callback 写进槽位后再 strdup；strdup 失败时 DECREF 了 callback
                // 却把指针留在表里 —— 后续 cleanup 会对同一槽位再 DECREF 一次（二次释放）。
                char* new_name = strdup(event_name);
                if (!new_name) {
                    PyErr_NoMemory();
                    return NULL;
                }

                Py_INCREF(callback);
                Py_DECREF(event_handlers[i].callback);
                free(event_handlers[i].event_name);

                event_handlers[i].callback = callback;
                event_handlers[i].event_name = new_name;
                event_handlers[i].is_kernel_event = false;
                // 复用已存在的工作线程（覆盖注册同一回调时不重建线程）
                if (!event_handlers[i].worker) event_handlers[i].worker = new EventHandlerWorker();

                // 覆盖注册也是一次"表变更"：必须让所有线程的存在性缓存失效。
                // 漏掉它时，若该事件此前从未有过处理器（缓存了 present=false），
                // 覆盖注册后 has_handlers_for() 仍返回 false，事件会被静默丢弃。
                bump_handler_table_version();

                // 日志关闭时不要白做 PyObject_Repr + 字符串拼接（覆盖注册同样高频）。
                if (Params::logger) {
                    PyObject* repr_str = PyObject_Repr(callback);
                    std::string c_str = repr_str ? (PyUnicode_AsUTF8(repr_str) ? PyUnicode_AsUTF8(repr_str) : "") : "";
                    // <common.system.eventHandler.EventHandler object at 0x12345678>
                    Py_XDECREF(repr_str);
                    Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] RegisterEngineHandler: Minecraft:Engine:" + event_name +
                        " "+c_str+" (Coverage)");
                    Logger::getInstance().log(LOG_VERBOSE, std::string() + "[Engine] register_event_id BusID: 0, EventID: " +
                        std::to_string(i + 1) + " (Overwrite update)");
                }

                Py_RETURN_NONE;
            }
        }
    }

    Py_INCREF(callback);

    if (handler_count >= handler_capacity) {
        int new_capacity = handler_capacity == 0 ? 10 : handler_capacity * 2;
        EventHandler* new_handlers = (EventHandler*)realloc(event_handlers,
            new_capacity * sizeof(EventHandler));
        if (!new_handlers) {
            Py_DECREF(callback);
            PyErr_NoMemory();
            return NULL;
        }
        event_handlers = new_handlers;
        handler_capacity = new_capacity;
    }

    // ⚠ 顺序很重要：先把 strdup / new 这些**会失败**的步骤做完，确认成功后
    char* dup_name = strdup(event_name);
    if (!dup_name) {
        Py_DECREF(callback);
        PyErr_NoMemory();
        return NULL;
    }
    EventHandlerWorker* new_worker = new EventHandlerWorker();

    event_handlers[handler_count].callback = callback;
    event_handlers[handler_count].event_name = dup_name;
    event_handlers[handler_count].is_kernel_event = false;
    event_handlers[handler_count].worker = new_worker;

    int new_handler_index = handler_count;
    handler_count++;
    bump_handler_table_version();   // 表已变更：使所有线程的存在性缓存失效

    int event_handler_count = 0;
    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].event_name &&
            strcmp(event_handlers[i].event_name, event_name) == 0) {
            event_handler_count++;
        }
    }

    // 日志关闭时不要白做 PyObject_Repr + 字符串拼接。
    if (Params::logger) {
        PyObject* repr_str = PyObject_Repr(callback);
        std::string c_str = repr_str ? (PyUnicode_AsUTF8(repr_str) ? PyUnicode_AsUTF8(repr_str) : "") : "";
        // <common.system.eventHandler.EventHandler object at 0x12345678>
        Py_XDECREF(repr_str);
        Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] RegisterEngineHandler: Minecraft:Engine:" + event_name +
            " "+c_str);
        Logger::getInstance().log(LOG_VERBOSE, std::string() + "[Engine] register_event_id BusID: 0, EventID: " +
            std::to_string(new_handler_index + 1) + ", EventHandlers: " + std::to_string(event_handler_count));
    }

    Py_RETURN_NONE;
}
static PyObject* register_kernel_event(PyObject* self, PyObject* args) {
    PyObject* callback;
    char* event_name;

    if (!PyArg_ParseTuple(args, "Os", &callback, &event_name)) {
        return NULL;
    }

    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError, "The first argument must be a callable object");
        return NULL;
    }

    if (!check_function_accepts_args(callback)) {
        PyErr_SetString(PyExc_TypeError, "The registered function must accept at least one argument.");
        return NULL;
    }

    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].event_name &&
            strcmp(event_handlers[i].event_name, event_name) == 0) {
            if (are_callables_equal(callback, event_handlers[i].callback)) {
                if (Params::logger) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] Info: The same callback function has already been registered to the event '" + event_name + "', perform overwrite operation");

                // S49：同上 —— 先成功分配新名字，再替换槽位，失败时旧登记保持完整。
                char* new_name = strdup(event_name);
                if (!new_name) {
                    PyErr_NoMemory();
                    return NULL;
                }

                Py_INCREF(callback);
                Py_DECREF(event_handlers[i].callback);
                free(event_handlers[i].event_name);

                event_handlers[i].callback = callback;
                event_handlers[i].event_name = new_name;
                event_handlers[i].is_kernel_event = true;
                // 复用已存在的工作线程（覆盖注册同一回调时不重建线程）
                if (!event_handlers[i].worker) event_handlers[i].worker = new EventHandlerWorker();

                // 覆盖注册即表变更：让所有线程的存在性缓存失效（见 engine_register 的同样处理）
                bump_handler_table_version();

                // 日志关闭时不要白做 PyObject_Repr + 字符串拼接（覆盖注册同样高频）。
                if (Params::logger) {
                    PyObject* repr_str = PyObject_Repr(callback);
                    std::string c_str = repr_str ? (PyUnicode_AsUTF8(repr_str) ? PyUnicode_AsUTF8(repr_str) : "") : "";
                    // <common.system.eventHandler.EventHandler object at 0x12345678>
                    Py_XDECREF(repr_str);
                    Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] RegisterEngineHandler: Minecraft:Engine:" + event_name +
                        " "+c_str+" (Coverage)");
                    Logger::getInstance().log(LOG_VERBOSE, std::string() + "[Engine] register_event_id BusID: 0, EventID: " +
                        std::to_string(i + 1) + " (Overwrite update)");
                }

                Py_RETURN_NONE;
            }
        }
    }

    Py_INCREF(callback);

    if (handler_count >= handler_capacity) {
        int new_capacity = handler_capacity == 0 ? 10 : handler_capacity * 2;
        EventHandler* new_handlers = (EventHandler*)realloc(event_handlers,
            new_capacity * sizeof(EventHandler));
        if (!new_handlers) {
            Py_DECREF(callback);
            PyErr_NoMemory();
            return NULL;
        }
        event_handlers = new_handlers;
        handler_capacity = new_capacity;
    }

    // ⚠ 顺序很重要：先把 strdup / new 这些**会失败**的步骤做完，确认成功后
    char* dup_name = strdup(event_name);
    if (!dup_name) {
        Py_DECREF(callback);
        PyErr_NoMemory();
        return NULL;
    }
    EventHandlerWorker* new_worker = new EventHandlerWorker();

    event_handlers[handler_count].callback = callback;
    event_handlers[handler_count].event_name = dup_name;
    event_handlers[handler_count].is_kernel_event = true;
    event_handlers[handler_count].worker = new_worker;

    int new_handler_index = handler_count;
    handler_count++;
    bump_handler_table_version();   // 表已变更：使所有线程的存在性缓存失效

    int event_handler_count = 0;
    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].event_name &&
            strcmp(event_handlers[i].event_name, event_name) == 0) {
            event_handler_count++;
        }
    }

    // 日志关闭时不要白做 PyObject_Repr + 字符串拼接。
    if (Params::logger) {
        PyObject* repr_str = PyObject_Repr(callback);
        std::string c_str = repr_str ? (PyUnicode_AsUTF8(repr_str) ? PyUnicode_AsUTF8(repr_str) : "") : "";
        // <common.system.eventHandler.EventHandler object at 0x12345678>
        Py_XDECREF(repr_str);
        Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] RegisterEngineHandler: Minecraft:Engine:" + event_name +
            " "+ c_str);
        Logger::getInstance().log(LOG_VERBOSE, std::string() + "[Engine] register_event_id BusID: 0, EventID: " +
            std::to_string(new_handler_index + 1) + ", EventHandlers: " + std::to_string(event_handler_count));
    }

    Py_RETURN_NONE;
}

static PyObject* engine_unregister(PyObject* self, PyObject* args) {
    PyObject* callback = NULL;
    char* event_name = NULL;

    if (!PyArg_ParseTuple(args, "s|O", &event_name, &callback)) {
        return NULL;
    }

    if (callback == NULL) {
        int removed_count = 0;

        for (int i = 0; i < handler_count; i++) {
            if (event_handlers[i].event_name &&
                strcmp(event_handlers[i].event_name, event_name) == 0) {
                if (event_handlers[i].callback) Py_DECREF(event_handlers[i].callback);
                free(event_handlers[i].event_name);
                // 释放该处理器的工作线程（detach+自删，不会因持 GIL 而 join 死锁）
                if (event_handlers[i].worker) {
                    event_handlers[i].worker->releaseOwner();
                    event_handlers[i].worker = NULL;
                }

                if (i < handler_count - 1) {
                    event_handlers[i] = event_handlers[handler_count - 1];
                }

                handler_count--;
                bump_handler_table_version();   // 表已变更
                i--;
                removed_count++;
            }
        }

        if (removed_count > 0) {
            if (Params::logger) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] Success from events '" + event_name +
                "' Remove from " + std::to_string(removed_count) + " processor");
            Py_RETURN_TRUE;
        }
        else {
            if (Params::logger) Logger::getInstance().log(LOG_WARN, std::string() + "[Engine] Warning: Event '" + event_name +
                "' No processor found");
            Py_RETURN_FALSE;
        }
    }

    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError, "The second argument must be a callable object");
        return NULL;
    }

    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].event_name &&
            strcmp(event_handlers[i].event_name, event_name) == 0 &&
            are_callables_equal(callback, event_handlers[i].callback)) {

            // 日志关闭时不要白做 PyObject_Repr（一次跨解释器调用 + 一份字符串）。
            // 原来这一块写在 if (Params::logger) 之外，每次 unregister 都白做。
            if (Params::logger) {
                PyObject* repr_str = PyObject_Repr(callback);
                std::string c_str = repr_str ? (PyUnicode_AsUTF8(repr_str) ? PyUnicode_AsUTF8(repr_str) : "") : "";
                // <common.system.eventHandler.EventHandler object at 0x12345678>
                Py_XDECREF(repr_str);
                Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] UnregisterEngineHandler: Minecraft:Engine:" + event_name +
                    " "+ c_str);
            }

            if (event_handlers[i].callback) Py_DECREF(event_handlers[i].callback);
            free(event_handlers[i].event_name);
            // 释放该处理器的工作线程（detach+自删，不会因持 GIL 而 join 死锁）
            if (event_handlers[i].worker) {
                event_handlers[i].worker->releaseOwner();
                event_handlers[i].worker = NULL;
            }

            if (i < handler_count - 1) {
                event_handlers[i] = event_handlers[handler_count - 1];
            }

            handler_count--;
            bump_handler_table_version();   // 表已变更

            if (Params::logger) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] Success from events '" + event_name + "' Remove the specified processor");
            Py_RETURN_TRUE;
        }
    }

    if (Params::logger) Logger::getInstance().log(LOG_WARN, std::string() + "[Engine] Warning: Not in event '" + event_name +
        "' Find the specified processor");
    Py_RETURN_FALSE;
}
/*
static PyObject* engine_unregister(PyObject* self, PyObject* args) {
    PyObject* callback;
    char* event_name;

    if (!PyArg_ParseTuple(args, "Os", &callback, &event_name)) {
        Py_RETURN_NONE;
    }

    int found_index = -1;
    for (int i = 0; i < handler_count; i++) {
        if (strcmp(event_handlers[i].event_name, event_name) == 0) {
            if (are_callables_equal(callback, event_handlers[i].callback)) {
                found_index = i;
                break;
            }
        }
    }

    if (found_index != -1) {
        Py_DECREF(event_handlers[found_index].callback);
        free(event_handlers[found_index].event_name);

        for (int i = found_index; i < handler_count - 1; i++) {
            event_handlers[i] = event_handlers[i + 1];
        }

        handler_count--;
        bump_handler_table_version();   // 表已变更

        if (Params::logger) Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] Unregister Event: " + event_name +
            ", Number of remaining handlers: " + std::to_string(handler_count));
    }
    else {
        if (Params::logger) Logger::getInstance().log(LOG_WARN, std::string() + "[Engine] Warning: No event handler found to unregister '" + event_name + "'");
    }

    Py_RETURN_NONE;
}
*/
static PyObject* engine_is_registered(PyObject* self, PyObject* args) {
    PyObject* callback;
    char* event_name;

    if (!PyArg_ParseTuple(args, "Os", &callback, &event_name)) {
        return NULL;
    }

    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].event_name &&
            strcmp(event_handlers[i].event_name, event_name) == 0) {
            if (are_callables_equal(callback, event_handlers[i].callback)) {
                Py_RETURN_TRUE;
            }
        }
    }

    Py_RETURN_FALSE;
}

static PyObject* engine_get_event_handler_count(PyObject* self, PyObject* args) {
    char* event_name;

    if (!PyArg_ParseTuple(args, "s", &event_name)) {
        return NULL;
    }

    int count = 0;
    for (int i = 0; i < handler_count; i++) {
        // 判空：strdup 失败留下的空槽位会让 strcmp(NULL, ...) 崩
        if (event_handlers[i].event_name &&
            strcmp(event_handlers[i].event_name, event_name) == 0) {
            count++;
        }
    }

    return PyLong_FromLong(count);
}

// 在**不持 GIL** 的前提下执行 fn（仅当当前线程确实持有 GIL 时才做释放/恢复）。
// trigger_event 的调用方按契约持有 GIL —— 若带着 GIL 空等，池工作线程拿不到 GIL
template <typename Fn>
static bool RunWithoutGIL(Fn&& fn) {
    if (PyGILState_Check() == 0) {
        // 本来就不持 GIL：直接执行（工作线程 / 接收线程的零 GIL 路径）。
        try {
            fn();
            return true;
        }
        catch (...) {
            return false;
        }
    }
    PyThreadState* save = PyEval_SaveThread();
    bool ok = true;
    try {
        fn();
    }
    catch (...) {
        ok = false;
    }
    PyEval_RestoreThread(save);
    return ok;
}

// trigger_event —— 全项目统一的事件派发入口。
// 【引用契约】args_array 是**借用**语义：内部每次 INCREF 都在对应路径归还，从不销毁调用方
void trigger_event(const char* event_name, PyObject* args_array) {
    // event_name 先判空：下面的日志构造与 NotifyChat 都会解引用它，
    // 空指针会崩在 std::string 构造函数里。
    if (!event_name) return;
    // 聊天活动标记（VectorUI 的 Portal 状态）：任意触发源的 on_text 都算，
    // 故放在「有无处理器」快速拒绝之前。
    if (strcmp(event_name, "on_text") == 0) VectorUI::NotifyChat();
    // ⚠ 逐事件日志一律留在 VERBOSE（默认关闭）：本函数是全项目最热的派发入口
    LOG(LOG_VERBOSE, "[Engine] do cpp Engine Wrapper Event: ", event_name);
    //PyGILState_STATE oldstate = PyGILState_Ensure();
    if (!event_handlers || !args_array) return;

    // ⚠ 这里曾有一道 `PyList_Check/PyTuple_Check` 类型门（不满足则记

    // 快速拒绝：本事件的处理器一个都没注册时，直接返回，跳过下面的
    // O(handler_count) strcmp 扫描。绝大多数逐包/逐实体事件属于此类
    // （插件只监听少数几个事件），命中缓存后这里只是一次整数比较。
    if (!has_handlers_for(event_name)) {
        // 原实现在这种情况下会走到循环尾、triggered_count==0，
        // ⚠ 同样降到 VERBOSE：插件可以自由地 trigger 一个「当前没人监听」的可选事件
        LOG(LOG_VERBOSE, "[Engine] Warning: Event '", event_name, "' has no registered handler");
        return;
    }

    // ============ 派发：先收集匹配项，再按数量分流提交 ============
    // 【零分配收集】N==1 是最常见形态，必须与改造前逐字节等价（连一次堆分配都不加）：
    constexpr size_t kInlineMatched = 4;
    PyObject* inline_matched[kInlineMatched];
    size_t n_inline = 0;
    std::vector<PyObject*> overflow;
    int sync_count = 0;          // worker 缺失、已当场同步执行的兜底项数

    for (int i = 0; i < handler_count; i++) {
        // 判空：strdup 失败会留下 event_name == NULL 的槽位，
        // strcmp(NULL, ...) 是段错误（与其它遍历路径保持一致）
        if (!event_handlers[i].event_name) continue;
        if (strcmp(event_handlers[i].event_name, event_name) != 0) continue;
        PyObject* callback = event_handlers[i].callback;
        EventHandlerWorker* worker = event_handlers[i].worker;
        if (!callback) continue;   // 已注销的槽位（清理路径可能留下空 callback）
        if (!worker) {
            // 防御兜底：worker 缺失时同步调用，保证事件不丢。
            // 与改造前同序：扫描到此即当场执行（不推迟到收集结束）。
            UiTaskScope ui_task_scope;   // 与异步路径一致地计入「派发中」
            PyObject* arg_tuple = PyTuple_New(1);
            // 判空后再注入参数：PyTuple_SetItem(NULL, ...) 会直接崩
            if (!arg_tuple) {
                PyErr_NoMemory();
                continue;
            }
            Py_INCREF(args_array);
            PyTuple_SetItem(arg_tuple, 0, args_array);
            try {
                PyObject* result = PyObject_CallObject(callback, arg_tuple);
                Py_DECREF(arg_tuple);
                if (result == NULL) {
                    PyErr_Print();
                }
                else {
                    Py_DECREF(result);
                }
            }
            catch (...) {
                Logger::getInstance().log(LOG_ERROR, "python call object error.");
                PyErr_Print();
                Py_DECREF(arg_tuple);
            }
            ++sync_count;
            continue;
        }
        // 走共享工作线程池的异步项：此处只登记，扫描结束后按总数分流提交
        if (n_inline < kInlineMatched) {
            inline_matched[n_inline++] = callback;
        }
        else {
            try {
                overflow.push_back(callback);
            }
            catch (...) {
                // 收集溢出（bad_alloc）：本项无法派发，如实记日志（不静默丢弃）
                Logger::getInstance().log(LOG_ERROR,
                    "[Engine] event match overflow alloc failed, one handler skipped");
            }
        }
    }

    const size_t async_total = n_inline + overflow.size();

    if (async_total == 1) {
        // ---- N==1：单发快路径，与改造前逐字节等价 ----
        // 同一 handler 的提交按 FIFO 被池消费，保证事件顺序性。
        PyObject* single_cb = (n_inline == 1) ? inline_matched[0] : overflow[0];
        Py_INCREF(single_cb);
        Py_INCREF(args_array);
        bool submitted = false;
        bool submit_threw = false;
        try {
            // 快路径：**不阻塞**（队列未满是常态，不付任何额外代价）。
            submitted = EventWorkerPool::instance().submit(
                EventTask(single_cb, args_array), /*blockWhenFull=*/false);
        }
        catch (...) {
            submit_threw = true;
        }
        if (!submitted && !submit_threw) {
            // 队列满：此时**禁止**带着 GIL 等 —— 工作线程执行任务前要取 GIL，
            // ⚠ 两次提交用的是同一对已 INCREF 的裸指针；第一次未被接受时任务
            const bool ok = RunWithoutGIL([&] {
                submitted = EventWorkerPool::instance().submit(
                    EventTask(single_cb, args_array), /*blockWhenFull=*/true);
            });
            if (!ok) {
                submit_threw = true;
            }
        }
        if (submit_threw) {
            Logger::getInstance().log(LOG_ERROR, "[Engine] submit event task threw.");
        }
        if (!submitted) {
            // 池队列满且等待超时（或进程收尾中）：任务未被接受，失败路径不会调用
            // EventTask::operator()，因此必须归还刚才 INCREF 的两个引用，否则每个
            Py_DECREF(single_cb);
            Py_DECREF(args_array);
        }
    }
    else if (async_total >= 2) {
        // ---- N>=2：整批一次入队 ----
        // 语义与逐次 submit 逐条等价（同一队列、同一入队顺序、同一失败回滚）。
        std::vector<std::function<void()>> tasks;
        std::vector<PyObject*> owners;   // 与 tasks 同序的 callback 表，仅用于失败回滚
        size_t accepted = 0;
        bool prepared = true;            // 装配（含全部 INCREF）是否完整完成
        bool submit_threw = false;       // 首次提交是否抛异常（抛出后禁止重试，避免重复入队）
        try {
            tasks.reserve(async_total);
            owners.reserve(async_total);
            // 阶段一：全部 INCREF（纯引用计数，不会抛），并按同序记进 owners
            for (size_t k = 0; k < n_inline; ++k) {
                Py_INCREF(inline_matched[k]);
                Py_INCREF(args_array);
                owners.push_back(inline_matched[k]);
            }
            for (size_t k = 0; k < overflow.size(); ++k) {
                Py_INCREF(overflow[k]);
                Py_INCREF(args_array);
                owners.push_back(overflow[k]);
            }
            // 阶段二：装配子任务（vector 扩容可能抛 bad_alloc）
            for (size_t k = 0; k < owners.size(); ++k) {
                tasks.emplace_back(EventTask(owners[k], args_array));
            }
        }
        catch (...) {
            // 装配中断：已装配那部分的 EventTask 析构**不归还**引用（EventTask 非
            // RAII），故置 prepared=false，下面按 accepted==0 对 owners 全额归还。
            Logger::getInstance().log(LOG_ERROR, "[Engine] event batch prepare threw.");
            prepared = false;
        }

        if (prepared && !tasks.empty()) {
            try {
                // 快路径：不阻塞（队列未满是常态）。
                accepted = EventWorkerPool::instance().submitBatch(
                    std::move(tasks), /*blockWhenFull=*/false);
            }
            catch (...) {
                Logger::getInstance().log(LOG_ERROR, "[Engine] event batch submit threw.");
                accepted = 0;
                // 抛出时可能已有部分任务入队却未计入 accepted —— 重试会导致重复
                // 派发（回调被执行两次、引用被 DECREF 两次），故禁止重试，按失败回滚。
                submit_threw = true;
            }
        }

        // 队列满：把**未被接受**的剩余项重新装配，在无 GIL 下重试阻塞式提交。
        // （与单发路径同理：持 GIL 等提交超时会把整个解释器冻住。）
        if (prepared && !submit_threw && accepted < owners.size()) {
            std::vector<std::function<void()>> retry;
            bool rebuilt = true;
            try {
                retry.reserve(owners.size() - accepted);
                for (size_t k = accepted; k < owners.size(); ++k) {
                    retry.emplace_back(EventTask(owners[k], args_array));
                }
            }
            catch (...) {
                rebuilt = false;   // 装配失败（bad_alloc）：剩余项按失败回滚
            }
            if (rebuilt && !retry.empty()) {
                const bool ok = RunWithoutGIL([&] {
                    accepted += EventWorkerPool::instance().submitBatch(
                        std::move(retry), /*blockWhenFull=*/true);
                });
                if (!ok) {
                    Logger::getInstance().log(LOG_ERROR, "[Engine] event batch retry threw.");
                }
            }
        }

        // 未被池接受的那部分：EventTask 未被调用，其析构不归还引用，必须在此归还
        //（含装配失败时的全额归还 —— 此时 accepted 恒为 0）。
        for (size_t k = accepted; k < owners.size(); ++k) {
            Py_DECREF(owners[k]);
            Py_DECREF(args_array);
        }
    }

    const int triggered_count = (int)async_total + sync_count;

    // 走到这里说明 has_handlers_for() 已确认存在匹配的处理器，
    // 因此 triggered_count 理论上必然 > 0。保留判断只作为防御，
    // "no registered handler" 的分支已在函数前半段的快速拒绝里输出。
    if (triggered_count > 0) {
        // 同款降噪：逐事件日志留在 VERBOSE（见函数入口的说明）。
        LOG(LOG_VERBOSE, "[Engine] Event Triggered: ", event_name,
            ", Number of remaining handlers: ", triggered_count);
    }

    //PyGILState_Release(oldstate);
}

// 便捷变参入口，语义与 trigger_event 一致（借用 args_list）。
// 差异：参数**同步**直接调用，不走线程池 —— va_list 里的 PyObject* 无法安全跨线程传递，
// 故只适合低频事件。全仓库当前无调用点（保留作 API 兼容）。
void trigger_event_with_args(const char* event_name, int arg_count, ...) {
    if (!event_handlers || !event_name) return;
    if (arg_count <= 0) return;

    PyGILState_STATE gstate = PyGILState_Ensure();

    // 快速拒绝：与 trigger_event 保持一致 —— 没有处理器时连参数列表都不必构造。
    // 原实现会白建 args_list / arg_tuple 再空转循环，属可避免的开销。
    if (!has_handlers_for(event_name)) {
        PyGILState_Release(gstate);
        return;
    }

    PyObject* args_list = PyList_New(arg_count);
    if (!args_list) {
        PyErr_NoMemory();
        PyGILState_Release(gstate);
        return;
    }

    va_list vl;
    va_start(vl, arg_count);

    for (int i = 0; i < arg_count; i++) {
        PyObject* arg = va_arg(vl, PyObject*);
        // 判空：Py_INCREF(NULL) 直接崩进程；且槽位留空会让 PyList_GetItem
        // 返回 NULL 且不设异常（与 setListItem 同源问题）。此处填 None 占位。
        if (!arg) {
            Py_INCREF(Py_None);
            PyList_SetItem(args_list, i, Py_None);
            continue;
        }
        Py_INCREF(arg);
        if (PyList_SetItem(args_list, i, arg) != 0) {
            // SetItem 失败时不窃取引用，需自行归还；
            // PyList_New 预置的槽位保持 NULL，交由下面统一补 None 占位。
            Py_DECREF(arg);
            Py_INCREF(Py_None);
            PyList_SetItem(args_list, i, Py_None);
        }
    }

    va_end(vl);

    int triggered_count = 0;
    // 在循环外创建一次 arg_tuple，所有匹配的 handler 复用
    // 原实现：每个 handler 创建新 PyTuple_New(1)，内容相同（都是 args_list）
    PyObject* arg_tuple = PyTuple_New(1);
    if (arg_tuple) {
        Py_INCREF(args_list);
        PyTuple_SetItem(arg_tuple, 0, args_list);

        for (int i = 0; i < handler_count; i++) {
            if (!event_handlers[i].event_name) continue;   // strdup 失败留下的空槽位
            if (!event_handlers[i].callback) continue;     // 已注销的槽位
            if (strcmp(event_handlers[i].event_name, event_name) != 0) continue;

            PyObject* result = PyObject_CallObject(event_handlers[i].callback, arg_tuple);

            if (result == NULL) {
                PyErr_Print();
            }
            else {
                Py_DECREF(result);
            }

            triggered_count++;
        }
        Py_DECREF(arg_tuple);
    }

    Py_DECREF(args_list);
    PyGILState_Release(gstate);

    LOG(LOG_VERBOSE, "[Engine] Trigger Event: ", event_name,
        ", triggered handlers: ", triggered_count);
}

static PyObject* engine_trigger(PyObject* self, PyObject* args) {
    char* event_name;
    PyObject* args_array = NULL;

    if (!PyArg_ParseTuple(args, "s|O", &event_name, &args_array)) {
        return NULL;
    }

    // 与真身 `engine.trigger(name, x)` 同语义：x **原样**成为 handler 的第 1 个位置参数。
    // ⚠ 不得把裸值（dict / str / int …）包装成 [x]：真身 init.py 的
    if (args_array == NULL) {
        args_array = PyList_New(0);   // 无参事件：handler 收到空 list（本工程统一约定）
        // ⚠ PyList_New 失败会留下 MemoryError。原来这里不检查，直接跳过 trigger
        // 并 Py_RETURN_NONE —— 带着未清的异常返回给解释器，CPython 会报
        // SystemError（"returned a result with an exception set"），错误信息与真因无关。
        if (!args_array) {
            PyErr_NoMemory();
            return NULL;
        }
    }
    else {
        Py_INCREF(args_array);
    }

    trigger_event(event_name, args_array);
    Py_DECREF(args_array);

    Py_RETURN_NONE;
}

static PyObject* engine_get_handler_count(PyObject* self, PyObject* args) {
    return PyLong_FromLong(handler_count);
}

static PyObject* engine_cleanup(PyObject* self, PyObject* args) {
    for (int i = 0; i < handler_count; i++) {
        // 判空：注册路径的 strdup/realloc 失败分支会留下 callback == NULL 的槽位，
        // 无条件 Py_DECREF(NULL) 会崩进程（见 engine_user_cleanup 的同样处理）。
        if (event_handlers[i].callback) {
            Py_DECREF(event_handlers[i].callback);
            event_handlers[i].callback = NULL;
        }
        free(event_handlers[i].event_name);
        event_handlers[i].event_name = NULL;
        // 释放工作线程（detach+自删，不持 GIL join）
        if (event_handlers[i].worker) {
            event_handlers[i].worker->releaseOwner();
            event_handlers[i].worker = NULL;
        }
    }
    free(event_handlers);
    event_handlers = NULL;
    handler_count = 0;
    handler_capacity = 0;
    bump_handler_table_version();   // 表已清空

    Logger::getInstance().log(LOG_INFO, "Clear all event handlers.");
    Py_RETURN_NONE;
}
// engine_user_cleanup / engine_kernel_cleanup 的唯一实现。
static PyObject* engine_cleanup_impl(bool kernel) {
    if (event_handlers == NULL || handler_count == 0) {
        Logger::getInstance().log(LOG_INFO, kernel
            ? "No kernel event handlers to clear."
            : "No user event handlers to clear.");
        Py_RETURN_NONE;
    }

    int new_count = 0;
    for (int i = 0; i < handler_count; i++) {
        if (event_handlers[i].is_kernel_event == kernel) {
            if (event_handlers[i].callback != NULL) {
                Py_DECREF(event_handlers[i].callback);
                event_handlers[i].callback = NULL;
            }
            if (event_handlers[i].event_name != NULL) {
                free(event_handlers[i].event_name);
                event_handlers[i].event_name = NULL;
            }
            // 释放该处理器的工作线程（detach+自删，不持 GIL join）
            if (event_handlers[i].worker) {
                event_handlers[i].worker->releaseOwner();
                event_handlers[i].worker = NULL;
            }
        }
        else {
            event_handlers[new_count] = event_handlers[i];
            new_count++;
        }
    }

    handler_count = new_count;
    bump_handler_table_version();   // 表已变更

    Logger::getInstance().logv(LOG_INFO, kernel
        ? "Clear all kernel event handlers, total remaining handlers: %d"
        : "Clear all user event handlers, total remaining handlers: %d", handler_count);
    Py_RETURN_NONE;
}

static PyObject* engine_user_cleanup(PyObject* self, PyObject* args) {
    return engine_cleanup_impl(false);
}
static PyObject* engine_kernel_cleanup(PyObject* self, PyObject* args) {
    return engine_cleanup_impl(true);
}

static PyObject* engine_get_events_info(PyObject* self, PyObject* args) {
    PyObject* result_dict = PyDict_New();
    if (!result_dict) return NULL;

    for (int i = 0; i < handler_count; i++) {
        // 判空：strdup 失败留下的空槽位会让 PyTextFromUtf8(NULL) 崩。
        // 注意这些槽位在注册/注销路径上都会被跳过，这里也必须保持一致。
        if (!event_handlers[i].event_name) continue;

        PyObject* event_name = PyTextFromUtf8(event_handlers[i].event_name);
        // 值必须是**回调对象本身**，不能是它的地址整数。
        PyObject* callback = event_handlers[i].callback;
        if (!event_name || !callback) {
            Py_XDECREF(event_name);
            PyErr_Clear();
            continue;
        }
        Py_INCREF(callback);   // 本函数持有一份，填入 list 后归还

        // PyDict_GetItem 返回**借用**引用。用返回值直接 PyList_Append 是安全的
        // （该键在本轮循环内不会被删除），但取到 NULL 时必须新建并填入。
        PyObject* handler_list = PyDict_GetItem(result_dict, event_name);
        if (!handler_list) {
            handler_list = PyList_New(0);
            if (!handler_list) {
                Py_DECREF(callback);
                Py_DECREF(event_name);
                PyErr_Clear();
                continue;
            }
            // 入表后归还本函数持有的那次引用；后续用借用指针即可
            if (PyDict_SetItem(result_dict, event_name, handler_list) != 0) {
                Py_DECREF(handler_list);
                Py_DECREF(callback);
                Py_DECREF(event_name);
                PyErr_Clear();
                continue;
            }
            Py_DECREF(handler_list);
        }

        // PyList_Append 不窃取引用，故仍需自行 DECREF callback
        if (PyList_Append(handler_list, callback) != 0) PyErr_Clear();
        Py_DECREF(callback);
        Py_DECREF(event_name);
    }

    return result_dict;
}

static PyObject* rpc(PyObject* self, PyObject* args) {
    char* data;
    Py_ssize_t length;
    if (!PyArg_ParseTuple(args, "y#", &data, &length))
        return NULL;
    PyRpc rpc{};
    rpc.rpcdata = std::string(data, length);
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    Py_BEGIN_ALLOW_THREADS
    inst->WritePacket(rpc);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}
static PyObject* settingscommand(PyObject* self, PyObject* args) {
    char* data;
    Py_ssize_t length;
    // command text: Py3 's#' accepts str and yields UTF-8 (this fixes the GBK issue)
    if (!PyArg_ParseTuple(args, "s#", &data, &length))
        return NULL;
    // ★ 通道重定向 ★ SettingsCommand(140) 在联机服上只本地执行，服务端不动世界；
    //   aiCommand（ModEvent ExecuteCommandEvent）由服务端按「玩家发指令」执行，
    //   是实测唯一能真正落地的那条路。能走就走，走不了再回退原 140 包。
    std::string text(data, (size_t)length);
    if (td_ai_cmd_route(text, NULL)) {
        if (std::shared_ptr<ConnectInstance> inst = get_connect_or_null())
            if (ClientInstance* ci = inst->getClientInstance()) ci->NoteCommandSent();
        LOG(LOG_VERBOSE, "settingscommand: routed to aiCommand bytes=", (int)length);
        Py_RETURN_NONE;
    }
    SettingsCommand cmd{};
    cmd.command = text;
    // 高频路径：批量下发时每秒可达数千次。改为 LOG_VERBOSE 并只记长度
    //（不输出指令内容，避免聊天/坐标写进日志）。
    LOG(LOG_VERBOSE, "settingscommand: received ", length, " bytes");
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    int rc = 0;
    Py_BEGIN_ALLOW_THREADS
    rc = inst->WritePacket(cmd);
    Py_END_ALLOW_THREADS
    // -2 = 命令包超长被本地拒投（见 PacketBase.h kMaxCommandPacketBytes）。
    // 单条路径显式抛；批量路径（settingscommand_batch）则跳过该条继续发，
    // 因为批量调用方（LC_Build）要的是「实际投递条数」，抛异常会打断整批。
    if (rc == -2) {
        SetApiError(ApiPacketError,
                    "command too long (packet would exceed the server's 512-byte limit); "
                    "split it into shorter commands");
        return NULL;
    }
    LOG(LOG_VERBOSE, "settingscommand: completed");
    Py_RETURN_NONE;
}
// ── engine.settingscommand_batch(list[str]) -> int（实际投递条数）────────────
// 契约来自部署侧 LC_Build/Build_common.py:687-718（_flush_batch），逐条对齐：
static PyObject* settingscommand_batch(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* seq = NULL;
    if (!PyArg_ParseTuple(args, "O", &seq)) return NULL;
    if (!PyList_Check(seq)) {
        PyErr_SetString(PyExc_TypeError, "settingscommand_batch(list[str]) 需要一个字符串列表");
        return NULL;
    }
    const Py_ssize_t total = PyList_GET_SIZE(seq);
    if (total <= 0) return PyLong_FromLong(0);
    // 一个包一条命令 ⇒ 总字节数不是约束（插件侧的 60KB 是它自己的攒批策略）。
    // 这里只防病态入参：单批条数上限，避免一次性搬出巨量 std::string。
    if (total > 100000) {
        PyErr_SetString(PyExc_ValueError, "settingscommand_batch: 单批条数超过 100000");
        return NULL;
    }
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 第一遍（持 GIL）：类型校验 + 取出 UTF-8 文本。任何一条不合格就整体失败，
    std::vector<const char*> cmdPtr;
    std::vector<Py_ssize_t> cmdLens;
    cmdPtr.reserve((size_t)total);
    cmdLens.reserve((size_t)total);
    for (Py_ssize_t i = 0; i < total; i++) {
        PyObject* item = PyList_GET_ITEM(seq, i);
        if (!PyUnicode_Check(item)) {
            PyErr_SetString(PyExc_TypeError, "settingscommand_batch: 列表元素必须是 str");
            return NULL;
        }
        Py_ssize_t len = 0;
        const char* s = PyUnicode_AsUTF8AndSize(item, &len);
        if (!s) return NULL;   // 已设异常（编码失败）
        cmdPtr.push_back(s);
        cmdLens.push_back(len);
    }
    // ★ 整批重定向到 aiCommand ★ 140 批量在联机服上同样是「本地执行」，
    //   实测要服务端落方块必须走 AI 命令通道。只有整批都投递成功才接管，
    //   部分失败（背压/断开）时回退原通道，避免一半走这里一半走 140 的乱序。
    {
        std::vector<std::string> plain;
        plain.reserve((size_t)total);
        for (Py_ssize_t i = 0; i < total; i++) {
            plain.emplace_back(cmdPtr[(size_t)i], (size_t)cmdLens[(size_t)i]);
        }
        const int routed = td_ai_cmd_route_batch(plain);
        if (routed == (int)total) {
            if (std::shared_ptr<ConnectInstance> inst = get_connect_or_null())
                if (ClientInstance* ci = inst->getClientInstance()) ci->NoteCommandSent();
            LOG(LOG_VERBOSE, "settingscommand_batch: routed to aiCommand ", routed, " 条");
            return PyLong_FromLong((long)routed);
        }
        if (routed > 0) {
            LOG(LOG_WARN, "settingscommand_batch: aiCommand 仅投递 ", routed, "/", (int)total,
                " 条，回退 140 通道重发整批");
        }
    }
    // 线格式常量：ID 140 的 varuint 固定 2 字节（8C 01），与 SettingsCommand::Serializ 一致。
    unsigned char idBuf[5] = { 0 };
    const size_t idLen = BinaryWriter::uint_to_varint((uint64_t)IDSettingsCommand, idBuf);
    // 攒批阈值：与发送段默认容量同量级。太小等于没合批，太大则第一次命令要等后续
    static const size_t kFlushBytes = 256 * 1024;
    int sent = 0;
    // frames 只用 capacity 承载「已分配空间」，长度由 framesLen 单独记账 —— 不再对每帧
    // 调 resize()：resize 扩容时会把新增区间**值初始化**（逐帧一次 memset），与注释里
    // 「绝不为每帧单独清零」的意图相反。这里改成按需倍增分配，指针直接写。
    std::vector<uint8_t> frames;
    size_t framesCap = 0;     // frames.size()（已分配字节数）
    size_t framesLen = 0;     // 已拼好的字节数
    uint32_t pending = 0;     // 当前段内的命令条数（必须与帧数一致，供保活记账）
    int skipped = 0;          // 超长被跳过的条数（不计入返回值，只记日志）
    bool aborted = false;
    // 预分配：按平均 ~64B/帧估，最多先要 64KB，避免小批也走一次倍增。
    frames.resize(64 * 1024);
    framesCap = frames.size();
    // 第二遍（放 GIL）：整批只进出 GIL 一次；每 256KB 调一次 WriteFramedBatch。
    // WritePacket 可能因高水位背压等 500ms，持 GIL 等会把所有 Python 线程一起冻住。
    Py_BEGIN_ALLOW_THREADS
    for (Py_ssize_t i = 0; i < total; i++) {
        const char* text = cmdPtr[(size_t)i];
        const size_t cmdLen = (size_t)cmdLens[(size_t)i];
        // 帧载荷 = varint(140) + varint(cmdLen) + 命令字节 + SuppressOutput(false)
        const size_t payloadLen = idLen
            + BinaryWriter::calculateVarintSizeFast((int32_t)cmdLen) + cmdLen + 1;
        const size_t need = BinaryWriter::calculateVarintSizeFast((int32_t)payloadLen) + payloadLen;
        // 单条超长：跳过，不打断整批（本函数契约是「返回实际投递条数」）。
        // 服务端收到超长命令包会 bad_packet 断线，代价远大于少发一条。
        if (need > kMaxCommandPacketBytes) {
            LOG(LOG_WARN, "settingscommand_batch: 第 ", (int)i, " 条超长已跳过 size=",
                (int)need, " limit=", (int)kMaxCommandPacketBytes);
            ++skipped;
            continue;
        }
        if (framesLen + need > framesCap) {
            // 按需倍增（摊还）：只在容量不足时增长。resize 只在这里发生，
            // 且增长到 2× 期望值，后续上千帧都不再触碰分配器。
            size_t want = framesCap ? framesCap * 2 : (64 * 1024);
            while (want < framesLen + need) want *= 2;
            frames.resize(want);
            framesCap = want;
        }
        uint8_t* p = frames.data() + framesLen;
        p += BinaryWriter::uint_to_varint((uint64_t)payloadLen, p);
        // 用全局 memcpy（本文件已包含 <string.h>）：跨平台下 std::memcpy 不保证由此暴露。
        memcpy(p, idBuf, idLen);
        p += idLen;
        p += BinaryWriter::uint_to_varint((uint64_t)cmdLen, p);
        if (cmdLen > 0) {
            memcpy(p, text, cmdLen);
            p += cmdLen;
        }
        *p = 0;                    // SuppressOutput = false
        framesLen += need;
        ++pending;
        if (framesLen >= kFlushBytes) {
            if (inst->WriteFramedBatch(frames.data(), framesLen, pending) != 0) {
                aborted = true;    // 背压超时/已断开：剩余命令未投递，回已投递数
                break;
            }
            sent += (int)pending;
            framesLen = 0;
            pending = 0;
        }
    }
    if (!aborted && pending > 0) {
        if (inst->WriteFramedBatch(frames.data(), framesLen, pending) == 0) {
            sent += (int)pending;
        }
    }
    Py_END_ALLOW_THREADS
    if (skipped > 0) {
        LOG(LOG_WARN, "settingscommand_batch: ", skipped, " 条超长被跳过（上限 ",
            (int)kMaxCommandPacketBytes, " 字节），其余 ", sent, "/", (int)total, " 条已投递");
    }
    LOG(LOG_VERBOSE, "settingscommand_batch: queued ", sent, "/", (int)total);
    return PyLong_FromLong((long)sent);
}

static PyObject* get_mcp_load_config(PyObject* self, PyObject* args) {
    return PyBool_FromLong(ConfigLoader::use_mcp);
}

static PyObject* message(PyObject* self, PyObject* args) {
    char* name;
    char* msg;
    if (!PyArg_ParseTuple(args, "ss", &name, &msg))
        return NULL;
    // 先做连接检查再建包：断线时不必白构造字符串（也避免把失败原因盖成序列化问题）。
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 身份字段先行（B5）：PlayerId / PlayerUid 是 chat 尾数组的必填项，任一为空时
    // 服务端解析「键值数组」可能读越界 → reason=90。拒绝发送比发一个身份残缺的包安全。
    // （放在 NotifyChat 之前：拒绝发送属于「什么都没发」，不该驱动 UI 的 Portal 状态。）
    int64_t runtimeId = 0;
    if (g_client_instance) {
        if (LocalPlayer* lp = g_client_instance->getLocalPlayer()) {
            runtimeId = lp->GetEntityRuntimeIDDirect();
        }
    }
    std::string playerUid = Params::GetAuthEntityId();
    if (playerUid.empty() && runtimeId != 0) {
        playerUid = std::to_string((unsigned long long)runtimeId);
    }
    if (Params::UserID.empty() || playerUid.empty()) {
        SetApiError(ApiNotReadyError, "identity not ready, refuse to send chat");
        return NULL;
    }
    // 发出的聊天同样驱动 UI 的 Portal 状态
    VectorUI::NotifyChat();
    Text text{};
    // 必须是 CHAT(1)：协议里只有 1/7/8 带 source_name，0(RAW) 由服务端发往客户端，
    // 客户端回发既没有 source 字段也与 Text::Serializ 的分支对不上（一发即 bad_packet）。
    text.type = 1;
    text.needs_translation = false;
    // 单条 chat 的字节上限由宿主定义（B5）：超长包服务端会判违规或直接坏包。
    // 按 UTF-8 边界截断到 kMaxChatBytes 以内，绝不切断多字节字符的续字节（10xxxxxx）——
    // 否则插件拿到的是乱码，服务端解析同样异常。最多只需回退 3 字节（UTF-8 最长 4 字节）。
    constexpr size_t kMaxChatBytes = 256;
    std::string msgText(msg);
    if (msgText.size() > kMaxChatBytes) {
        size_t cut = kMaxChatBytes;
        while (cut > 0 && (static_cast<unsigned char>(msgText[cut]) & 0xC0) == 0x80) --cut;
        LOG(LOG_WARN, "[message] chat too long: ", (int)msgText.size(), " -> ", (int)cut,
            " bytes (limit ", (int)kMaxChatBytes, ")");
        msgText.resize(cut);
    }
    // 出站只读 _data/_data2（Serializ 的唯一数据源），不再重复拷一份到
    // source_name/message（那两个字段用于入站解析结果）。
    text._data  = std::string(name);
    text._data2 = msgText;
    // NetEase 定制的 chat 尾部数组。线上实测（text_wire.log 的 rx 原文）服务端发的就是
    text.netease_extra.push_back("PlayerId");
    text.netease_extra.push_back(Params::UserID);
    text.netease_extra.push_back("PlayerUid");
    text.netease_extra.push_back(playerUid);
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    Py_BEGIN_ALLOW_THREADS
    inst->WritePacket(text);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}
static PyObject* command(PyObject* self, PyObject* args) {
    char* name;
    if (!PyArg_ParseTuple(args, "s", &name))
        return NULL;
    // 同 settingscommand：能走 aiCommand 就走（77 包在部分服上同样不执行）
    if (td_ai_cmd_route(std::string(name), NULL)) {
        if (std::shared_ptr<ConnectInstance> inst = get_connect_or_null())
            if (ClientInstance* ci = inst->getClientInstance()) ci->NoteCommandSent();
        LOG(LOG_VERBOSE, "command: routed to aiCommand");
        Py_RETURN_NONE;
    }
    std::string padding;
    padding = Easy::fillRandomBytes(padding, 16);
    CommandRequest cmd;
    cmd.RandomUUID = padding;
    cmd.command = name;
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    int rc = 0;
    Py_BEGIN_ALLOW_THREADS
    rc = inst->WritePacket(cmd);
    Py_END_ALLOW_THREADS
    // -2 = 命令包超长被本地拒投（服务端会以 bad_packet 踢人，见 PacketBase.h 的说明）。
    // 必须显式抛：旧实现忽略返回值，插件以为命令发出去了，实际什么都没发生。
    if (rc == -2) {
        SetApiError(ApiPacketError,
                    "command too long (packet would exceed the server's 512-byte limit); "
                    "split it into shorter commands");
        return NULL;
    }
    Py_RETURN_NONE;
}
static PyObject* command_guid(PyObject* self, PyObject* args) {
    char* name;
    char* guid;
    Py_ssize_t length;
    if (!PyArg_ParseTuple(args, "sy#", &name, &guid, &length))
        return NULL;
    std::string padding;
    CommandRequest cmd;
    cmd.RandomUUID = std::string(guid, length);
    cmd.command = name;
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    int rc = 0;
    Py_BEGIN_ALLOW_THREADS
    rc = inst->WritePacket(cmd);
    Py_END_ALLOW_THREADS
    if (rc == -2) {
        SetApiError(ApiPacketError,
                    "command too long (packet would exceed the server's 512-byte limit); "
                    "split it into shorter commands");
        return NULL;
    }
    Py_RETURN_NONE;
}
static PyObject* send_binary(PyObject* self, PyObject* args) {
    char* data;
    Py_ssize_t length;
    if (!PyArg_ParseTuple(args, "y#", &data, &length))
        return NULL;
    std::string pack(data,length);
    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    Py_BEGIN_ALLOW_THREADS
    inst->WritePacket(pack);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}

extern ConnectInstance* RakNet_connect;
static PyObject* do_login(PyObject* self, PyObject* args) {
    //NtUniSDK::SdkMgr

#ifdef Linker_NtUniSdk
    Logger::getInstance().log(LOG_INFO, "[UniSdk] do login.");
    NtUniSDK::INtUniSdkGamerInterface* ptr = *(NtUniSDK::INtUniSdkGamerInterface**)ctx;
    auto CallLoginFunction = reinterpret_cast<void(__stdcall*)(NtUniSDK::INtUniSdkGamerInterface*)>(ptr->func15);
    auto RunLoopFunc = reinterpret_cast<void(__stdcall*)(NtUniSDK::INtUniSdkGamerInterface*, float)>(ptr->func20);
    auto GetSauth = reinterpret_cast<char* (__stdcall*)(NtUniSDK::INtUniSdkGamerInterface*, const char*)>(ptr->func12);
    CallLoginFunction(ctx);
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
        if (RunLoopFunc) {
            RunLoopFunc(ctx, 0.05f);
        }
        std::string dstr = (char*)GetSauth(ctx, "SAUTH_JSON");
        if (dstr != str) {
            str = dstr;
            break;
        }
    }

    std::cout << str << std::endl;
#endif // !Linker_NtUniSdk

    Py_RETURN_NONE;
}
static PyObject* system_cmd(PyObject* self, PyObject* args) {
    char* message;

    if (!PyArg_ParseTuple(args, "s", &message)) {
        return NULL;
    }
    system(message);

    Py_RETURN_NONE;
}
// engine.exit() —— 主动结束进程。不能用 Py_Finalize：它要求本线程是唯一 Python 线程，
static PyObject* exit_process(PyObject* self, PyObject* args) {
    LOG(LOG_INFO, "[Engine] exit() requested by plugin; terminating process");
    Params::RequestExit(EXIT_SUCCESS);
    Py_RETURN_NONE;
}
// engine.quit(message='', flush_timeout_ms=500) —— 优雅离服（区别于 exit() 的「结束进程」）。
static PyObject* quit_process(PyObject* self, PyObject* args) {
    const char* message = "";
    int flushTimeoutMs = 500;
    if (!PyArg_ParseTuple(args, "|si", &message, &flushTimeoutMs)) {
        return NULL;
    }
    ClientInstance* ci = g_client_instance;
    if (!ci) {
        // 未连接：与 quitGame 语义一致（只做清理、不发包）。
        Py_RETURN_FALSE;
    }
    if (ci->quitGame(message ? message : "", flushTimeoutMs)) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}
static PyObject* get_server_ip(PyObject* self, PyObject* args) {
    return PyTextFromUtf8(Params::ServerIP.c_str());
}
static PyObject* get_server_port(PyObject* self, PyObject* args) {
    return PyLong_FromLong(Params::ServerPort);
}
static PyObject* get_server_sid(PyObject* self, PyObject* args) {
    return PyTextFromUtf8(Params::NeteaseServerID.c_str());
}
#define INT_TO_BOOL(x)  ((x) != 0 ? 1 : 0)

// engine.getBlockNameByRuntimeId(hash) —— 把方块 runtime id（= palette hash）反查成名字。
static PyObject* get_block_name(PyObject* self, PyObject* args) {
    long long hash = 0;
    if (!PyArg_ParseTuple(args, "L", &hash)) return NULL;
    if (hash <= 0 || hash > 0xFFFFFFFFLL) Py_RETURN_NONE;
    std::string name;
    std::string states;
    if (!SubChunkClient::GetBlockNameByHash((uint32_t)hash, name, states)) Py_RETURN_NONE;
    PyObject* dict = PyDict_New();
    if (!dict) return NULL;
    dict_set_item(dict, "name", PyTextFromUtf8(name.c_str()));
    dict_set_item(dict, "states", PyTextFromUtf8(states.c_str()));
    return dict;
}

static PyObject* command_update(PyObject* self, PyObject* args) {
    int x;
    int y;
    int z;
    int type;
    PyObject* keep_redstone;
    bool keep_redstone_;
    PyObject* co;
    bool co_;
    int tick;
    PyObject* sta_tick;
    bool sta_tick_;
    char* cmd;
    char* cName;
    if (!PyArg_ParseTuple(args, "iiiiOOiOss", &x, &y, &z, &type, &keep_redstone, &co, &tick, &sta_tick, &cmd, &cName)) {
        return NULL;
    }
    if (!PyBool_Check(keep_redstone)) {
        PyErr_SetString(PyExc_TypeError, "Expected a boolean argument (True/False)");
        return NULL;
    }
    keep_redstone_ = INT_TO_BOOL(PyObject_IsTrue(keep_redstone));
    if (!PyBool_Check(co)) {
        PyErr_SetString(PyExc_TypeError, "Expected a boolean argument (True/False)");
        return NULL;
    }
    co_ = INT_TO_BOOL(PyObject_IsTrue(co));
    if (!PyBool_Check(sta_tick)) {
        PyErr_SetString(PyExc_TypeError, "Expected a boolean argument (True/False)");
        return NULL;
    }
    sta_tick_ = INT_TO_BOOL(PyObject_IsTrue(sta_tick));
    CommandBlockUpdate cbu;
    BlockPos pos;
    pos.x = x;
    pos.y = y;
    pos.z = z;
    cbu.Block = true;
    cbu.Position = pos;
    cbu.Conditional = co_;
    cbu.ExecuteOnFirstTick = sta_tick_;
    cbu.Mode = type;
    cbu.Name = cName;
    cbu.Command = cmd;
    cbu.NeedsRedstone = keep_redstone_;
    cbu.ShouldTrackOutput = false;
    cbu.TickDelay = tick;

    std::shared_ptr<ConnectInstance> inst = get_connect_or_null();
    if (!inst) {
        SetNotReadyError();
        return NULL;
    }
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    Py_BEGIN_ALLOW_THREADS
    inst->WritePacket(cbu);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}
static PyObject* getparams(PyObject* self, PyObject* args) {
    const std::vector<std::string>& cpp_params = Params::params;

    PyObject* py_list = PyList_New(cpp_params.size());
    if (py_list == NULL) {
        PyErr_SetString(PyExc_MemoryError, "Failed to create Python list for params");
        return NULL;
    }

    for (size_t i = 0; i < cpp_params.size(); ++i) {
        PyObject* py_str = PyTextFromGbk(cpp_params[i].c_str());
        if (py_str == NULL) {
            Py_DECREF(py_list);
            PyErr_SetString(PyExc_ValueError, "Failed to convert param string");
            return NULL;
        }

        int ret = PyList_SetItem(py_list, i, py_str);
        if (ret != 0) {
            Py_DECREF(py_list);
            Py_DECREF(py_str);
            PyErr_SetString(PyExc_RuntimeError, "Failed to set param to list");
            return NULL;
        }
    }

    return py_list;
}

static PyObject* get_entity_runtime_id(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    return PyLong_FromLongLong(ci->getLocalPlayer()->GetSnapshot().entityRuntimeID);
}
// JsonValueToPy / JsonStrToPy 见 py_json_bridge.h（跨模块共享：
// ToolDelta 兼容层也要做同样的转换，不再各存一份）。

// 方块名过滤：精确匹配，或以 '*' 开头的模式按后缀匹配
//（插件用 "*shulker_box" 覆盖 minecraft:shulker_box 与全部染色变体）。
static bool NameFilterMatch(const std::set<std::string>& filter, const std::string& name) {
    if (filter.empty()) return true;
    if (filter.find(name) != filter.end()) return true;
    for (std::set<std::string>::const_iterator it = filter.begin(); it != filter.end(); ++it) {
        if (it->size() < 2 || (*it)[0] != '*') continue;
        const std::string suffix = it->substr(1);
        if (name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
    }
    return false;
}

static PyObject* get_subchunk_blocks(PyObject* self, PyObject* args) {
    int ox, oy, oz;
    PyObject* offsets_list;
    PyObject* names_list = NULL;       // 可选：只返回这些方块名（'*xxx' = 后缀匹配）
    PyObject* positions_list = NULL;   // 可选：只返回这些坐标 (x,y,z)
    if (!PyArg_ParseTuple(args, "iiiO|OO", &ox, &oy, &oz, &offsets_list,
                          &names_list, &positions_list)) {
        return NULL;
    }
    if (!PyList_Check(offsets_list)) {
        PyErr_SetString(PyExc_TypeError, "offsets must be a list of (dx,dy,dz)");
        return NULL;
    }
    std::vector<std::array<int8_t, 3>> offsets;
    Py_ssize_t n = PyList_Size(offsets_list);
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject* item = PyList_GetItem(offsets_list, i);
        if (!PySequence_Check(item) || PySequence_Size(item) < 3) {
            PyErr_SetString(PyExc_TypeError, "each offset must be a 3-tuple/list");
            return NULL;
        }
        std::array<int8_t, 3> o{};
        for (int j = 0; j < 3; j++) {
            // PySequence_GetItem 在 __getitem__ 抛异常时返回 NULL，
            // 直接把它交给 PyLong_AsLong 会解引用空指针（段错误）。
            // 插件传自定义序列（生成器/带副作用的 __getitem__）即可触发。
            PyObject* v = PySequence_GetItem(item, j);
            if (!v) return NULL;
            const long iv = PyLong_AsLong(v);
            Py_DECREF(v);
            if (iv == -1 && PyErr_Occurred()) return NULL;
            // 目标类型是 int8_t：超范围必须显式报错，不能静默截断成任意偏移。
            if (iv < -128 || iv > 127) {
                PyErr_SetString(PyExc_ValueError, "offset component out of int8 range");
                return NULL;
            }
            o[j] = (int8_t)iv;
        }
        offsets.push_back(o);
    }

    // ---- 可选过滤器 ----
    std::set<std::string> nameFilter;
    std::set<std::tuple<long long, long long, long long>> posFilter;
    if (names_list && names_list != Py_None) {
        if (!PyList_Check(names_list)) {
            PyErr_SetString(PyExc_TypeError, "names must be a list of str");
            return NULL;
        }
        Py_ssize_t nn = PyList_Size(names_list);
        for (Py_ssize_t i = 0; i < nn; i++) {
            PyObject* v = PyList_GetItem(names_list, i);   // 借用引用
            if (!v || !PyUnicode_Check(v)) continue;
            const char* s = PyUnicode_AsUTF8(v);
            if (s) nameFilter.insert(s);
            else PyErr_Clear();
        }
    }
    if (positions_list && positions_list != Py_None) {
        if (!PyList_Check(positions_list)) {
            PyErr_SetString(PyExc_TypeError, "positions must be a list of (x,y,z)");
            return NULL;
        }
        Py_ssize_t pn = PyList_Size(positions_list);
        for (Py_ssize_t i = 0; i < pn; i++) {
            PyObject* item = PyList_GetItem(positions_list, i);
            if (!item || !PySequence_Check(item)) continue;
            // PySequence_Size 失败会留下异常；不清理会让下一个 C-API 调用带着
            // 未处理的异常返回，随后被解释器当成 SystemError。
            const Py_ssize_t itemLen = PySequence_Size(item);
            if (itemLen < 3) { PyErr_Clear(); continue; }
            long long c[3] = { 0, 0, 0 };
            bool bad = false;
            for (int j = 0; j < 3; j++) {
                PyObject* v = PySequence_GetItem(item, j);
                if (!v) { PyErr_Clear(); bad = true; break; }
                c[j] = PyLong_AsLongLong(v);
                Py_DECREF(v);
                if (c[j] == -1 && PyErr_Occurred()) { PyErr_Clear(); bad = true; break; }
            }
            if (!bad) posFilter.emplace(c[0], c[1], c[2]);
        }
    }
    const bool filtered = !nameFilter.empty() || !posFilter.empty();

    std::vector<SubChunkClient::BlockData> blocks;
    bool req_ok;
    LOG(LOG_VERBOSE, "[Engine] get_subchunk_blocks origin=(", ox, ",", oy, ",", oz,
        ") offsets=", (int)offsets.size());
    Py_BEGIN_ALLOW_THREADS   // 释放 GIL:等待响应时让接收线程能处理 174 包 + Python 回调
    req_ok = SubChunkClient::RequestBlocks(ox, oy, oz, offsets, blocks);
    Py_END_ALLOW_THREADS
    // named：注册表认得的方块数。解析出的方块 hash 对不上本地注册表时 name 为空，
    // 插件无法识别它是不是箱子 —— 排查「扫不到空箱子」时看这个数最直接。
    int named = 0;
    for (size_t i = 0; i < blocks.size(); i++) {
        if (!blocks[i].name.empty()) named++;
    }
    LOG(LOG_VERBOSE, "[Engine] get_subchunk_blocks result ok=", (int)req_ok,
        " blocks=", (int)blocks.size(), " named=", named);
    if (!req_ok) {
        SetApiError(ApiConnectionError, "SubChunk request failed or timed out");
        return NULL;
    }

    // 过滤后先数命中数，再按精确容量建列表（避免逐块 PyList_Append 反复扩容）。
    size_t keepCount = blocks.size();
    if (filtered) {
        keepCount = 0;
        for (size_t i = 0; i < blocks.size(); i++) {
            const auto& b = blocks[i];
            bool keep = false;
            if (!nameFilter.empty() && NameFilterMatch(nameFilter, b.name)) keep = true;
            if (!keep && !posFilter.empty()) {
                keep = posFilter.count(std::make_tuple((long long)b.x, (long long)b.y,
                                                       (long long)b.z)) != 0;
            }
            if (keep) keepCount++;
        }
    }
    PyObject* result = PyList_New((Py_ssize_t)keepCount);
    if (!result) return NULL;
    Json::Reader jreader;
    Py_ssize_t outIndex = 0;
    // ★ states 记忆化：同一个 palette hash 的 states_json 是**逐块完全重复**的短串
    std::unordered_map<uint32_t, PyObject*> statesCache;
    for (size_t i = 0; i < blocks.size(); i++) {
        const auto& b = blocks[i];
        if (filtered) {
            bool keep = false;
            if (!nameFilter.empty() && NameFilterMatch(nameFilter, b.name)) keep = true;
            if (!keep && !posFilter.empty()) {
                keep = posFilter.count(std::make_tuple((long long)b.x, (long long)b.y,
                                                       (long long)b.z)) != 0;
            }
            if (!keep) continue;
        }
        PyObject* d = PyDict_New();
        if (!d) { Py_DECREF(result); return NULL; }
        // PyDict_SetItemString 不窃取 value 引用 —— 必须用临时变量 + DECREF，否则每块泄漏 6 个对象
        PyObject* vs[6];
        vs[0] = PyLong_FromLong(b.x);
        vs[1] = PyLong_FromLong(b.y);
        vs[2] = PyLong_FromLong(b.z);
        vs[3] = PyUnicode_FromString(b.name.c_str());
        vs[4] = NULL;
        // 服务端 palette 的原始 hash：本地注册表不认识该方块时 name 为空，但 hash 仍有效，
        // 插件可原样传给 openContainer 直接点方块（绕过 name/states -> hash 的重建）。
        vs[5] = PyLong_FromUnsignedLong((unsigned long)b.hash);
        // 同一 hash 只解析一次；命中缓存时直接复用（INCREF）。
        auto cit = statesCache.find(b.hash);
        if (cit != statesCache.end()) {
            vs[4] = cit->second;
            Py_INCREF(vs[4]);
        } else {
            Json::Value sj;
            PyObject* sv = jreader.parse(b.states_json, sj) ? JsonValueToPy(sj) : nullptr;
            if (!sv) sv = PyDict_New();
            statesCache.emplace(b.hash, sv);
            vs[4] = sv;
            Py_INCREF(vs[4]);
        }
        const char* keys[6] = { "x", "y", "z", "name", "states", "hash" };
        bool ok = true;
        for (int k = 0; k < 6; k++) {
            if (!vs[k]) { ok = false; continue; }   // 异常已设置，仍要释放其余已建对象
            int rc = PyDict_SetItemString(d, keys[k], vs[k]);
            Py_DECREF(vs[k]);
            if (rc != 0) ok = false;
        }
        if (!ok) { Py_DECREF(d); Py_DECREF(result); return NULL; }
        // PyList_SetItem 窃取 d 引用
        if (PyList_SetItem(result, outIndex++, d) != 0) {
            Py_DECREF(d);
            Py_DECREF(result);
            for (auto& kv : statesCache) Py_DECREF(kv.second);   // 缓存里每个对象一份归我们所有
            return NULL;
        }
    }
    for (auto& kv : statesCache) Py_DECREF(kv.second);
    return result;
}

static PyObject* disabled_auth_input(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci) { SetNotReadyError(); return NULL; }
    ci->SetSourceAuthInput(false);
    Py_RETURN_NONE;
}
static PyObject* enable_auth_input(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci) { SetNotReadyError(); return NULL; }
    // 必须走显式接口：解除插件禁用并真的打开。走 SetSourceAuthInput(true)
    // 在「已被插件禁用」时会被直接忽略（那是防 fly/login 偷偷重开的闸）。
    ci->EnableAuthInputExplicit();
    Py_RETURN_NONE;
}
static PyObject* get_auth_input(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci) { SetNotReadyError(); return NULL; }
    return PyBool_FromLong(ci->GetSourceAuthInput());
}
static PyObject* respawn(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    ci->respawn();
    Py_RETURN_NONE;
}
// 协议监听登记表（本轮新增）
// ⚠ 表内回调持**强引用**：插件模块被回收后回调对象仍然存活，重放不会拿到野指针。
namespace {
struct PendingProtocolReg {
    uint32_t packetId = 0;
    PyObject* callback = nullptr;   // 强引用（表内唯一所有者）
    bool isKernel = false;
    bool structured = false;
    int priority = 0;
};

std::mutex g_pendingRegMutex;
std::vector<PendingProtocolReg> g_pendingRegs;

// ⚠ 调用方必须已持 GIL（要 Py_INCREF）。
void rememberProtocolReg(uint32_t packetId, PyObject* callback, bool isKernel, bool structured,
                         int priority)
{
    std::lock_guard<std::mutex> lock(g_pendingRegMutex);
    for (auto& r : g_pendingRegs) {
        if (r.packetId == packetId && r.callback == callback) {
            r.isKernel = isKernel;
            r.structured = structured;
            r.priority = priority;
            return;
        }
    }
    Py_INCREF(callback);
    PendingProtocolReg reg;
    reg.packetId = packetId;
    reg.callback = callback;
    reg.isKernel = isKernel;
    reg.structured = structured;
    reg.priority = priority;
    g_pendingRegs.push_back(reg);
}

// ⚠ 调用方必须已持 GIL（要 Py_DECREF）。callback 为空 = 摘除该包号的全部登记。
void forgetProtocolReg(uint32_t packetId, PyObject* callback)
{
    // S51：持 g_pendingRegMutex 时不能做 Py_DECREF —— 回调对象的 __del__ 可能
    // 再次调用本函数/register，同一把非递归 mutex 会自死锁。
    // 锁内只摘除条目并收集待释放指针，释放动作放到锁外。
    std::vector<PyObject*> to_release;
    {
        std::lock_guard<std::mutex> lock(g_pendingRegMutex);
        for (auto it = g_pendingRegs.begin(); it != g_pendingRegs.end();) {
            if (it->packetId == packetId && (callback == nullptr || it->callback == callback)) {
                if (it->callback) to_release.push_back(it->callback);
                it = g_pendingRegs.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (PyObject* cb : to_release) {
        Py_DECREF(cb);
    }
}
} // namespace

void ReplayPythonProtocolEvents(ConnectInstance* conn)
{
    if (!conn) return;
    // ConnectInstance 构造点可能早于 Python 运行时初始化（或已在解释器收尾阶段）：
    // 此时 PyGILState_Ensure 的行为不可依赖，必须先判解释器状态再碰任何 PyObject。
    if (!Py_IsInitialized()) return;
    // 与登记路径同序取锁（先 GIL 后 mutex），不会与 register_* 形成反向等待。
    PyGILState_STATE gstate = PyGILState_Ensure();
    std::vector<PendingProtocolReg> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_pendingRegMutex);
        snapshot.reserve(g_pendingRegs.size());
        for (auto& r : g_pendingRegs) {
            Py_XINCREF(r.callback);      // 取出期间表可能被别的线程改写
            snapshot.push_back(r);
        }
    }
    for (auto& r : snapshot) {
        if (!r.callback) continue;
        if (r.structured) {
            conn->RegisterStructuredReceiveCallBack(r.packetId, r.callback, r.isKernel, r.priority);
        } else {
            conn->RegisterReceiveCallBack(r.packetId, r.callback, r.isKernel, r.priority);
        }
        Py_DECREF(r.callback);
    }
    if (!snapshot.empty()) {
        LOG(LOG_INFO, "[Engine] Replayed ", (int)snapshot.size(),
            " python protocol listener(s) onto the new connection");
    }
    PyGILState_Release(gstate);
}
// engine.register_protocol_event(packet_id, callback, is_kernel[, priority])
// priority（M16）：数值越大越先派发，默认 0。契约来源 = ToolDelta 的
static PyObject* register_protocol_event(PyObject* self, PyObject* args) {
    PyObject* callback;
    uint32_t packet_id;
    PyObject* is_kernel;
    bool is_kernel_c;
    int priority = 0;
    if (!PyArg_ParseTuple(args, "IOO|i", &packet_id, &callback, &is_kernel, &priority)) {
        return NULL;
    }
    if (!PyBool_Check(is_kernel)) {
        PyErr_SetString(PyExc_TypeError, "Expected a boolean argument (True/False)");
        return NULL;
    }
    is_kernel_c = INT_TO_BOOL(PyObject_IsTrue(is_kernel));

    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError, "parameter must be callable");
        return NULL;
    }
    if (!check_function_accepts_args(callback)) {
        PyErr_SetString(PyExc_TypeError, "The registered function must accept at least one argument.");
        return NULL;
    }
    std::shared_ptr<ConnectInstance> conn = get_connect_or_null();
    // 先登记（无连接也登记）：建连 / 重连时由 ReplayPythonProtocolEvents 自动挂上。
    rememberProtocolReg(packet_id, callback, is_kernel_c, false, priority);
    if (!conn) {
        // 不再抛 NotReadyError：注册本身是无副作用的状态记录，真正的派发要等连接。
        if (Params::logger) Logger::getInstance().log(LOG_INFO,
            std::string() + "[Engine] no connection yet, protocol listener deferred: packet " +
            std::to_string(packet_id));
        Py_RETURN_NONE;
    }
    conn->RegisterReceiveCallBack(packet_id, callback, is_kernel_c, priority);
    // 同上：Repr 只在日志开着时才做。原来两行 Repr + 两条 if(logger) 分开写，
    // 日志关闭时 Repr 仍跑（并且 Py_XDECREF 在一个局部块外靠 repr_str 传播）。
    if (Params::logger) {
        PyObject* repr_str = PyObject_Repr(callback);
        std::string c_str = repr_str ? (PyUnicode_AsUTF8(repr_str) ? PyUnicode_AsUTF8(repr_str) : "") : "";
        // <common.system.eventHandler.EventHandler object at 0x12345678>
        Py_XDECREF(repr_str);
        Logger::getInstance().log(LOG_INFO, std::string() + "[Engine] RegisterEngineHandler: Minecraft:Engine:" + std::to_string(packet_id) +
            " "+ c_str);
        Logger::getInstance().log(LOG_VERBOSE, std::string() + "[Engine] register_event_id BusID: 0, EventID: " +
            std::to_string(packet_id + 1) + ", EventHandlers: " + std::to_string(packet_id));
    }

    Py_RETURN_NONE;
}
// engine.register_structured_protocol_event(packet_id, callback[, is_kernel[, priority]])
static PyObject* register_structured_protocol_event(PyObject* self, PyObject* args) {
    PyObject* callback = nullptr;
    uint32_t packet_id = 0;
    int is_kernel = 0;
    int priority = 0;
    if (!PyArg_ParseTuple(args, "IO|pi", &packet_id, &callback, &is_kernel, &priority)) {
        return NULL;
    }
    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError, "callback must be callable");
        return NULL;
    }
    std::shared_ptr<ConnectInstance> conn = get_connect_or_null();
    rememberProtocolReg(packet_id, callback, is_kernel != 0, true, priority);
    if (!conn) {
        if (Params::logger) Logger::getInstance().log(LOG_INFO,
            std::string() + "[Engine] no connection yet, structured protocol listener deferred: packet " +
            std::to_string(packet_id));
        Py_RETURN_NONE;
    }
    conn->RegisterStructuredReceiveCallBack(packet_id, callback, is_kernel != 0, priority);
    Py_RETURN_NONE;
}

// engine.unregister_protocol_event(packet_id, callback)
static PyObject* unregister_protocol_event(PyObject* self, PyObject* args) {
    PyObject* callback = nullptr;
    uint32_t packet_id = 0;
    if (!PyArg_ParseTuple(args, "IO", &packet_id, &callback)) {
        return NULL;
    }
    forgetProtocolReg(packet_id, callback);
    if (auto conn = get_connect_or_null()) {
        conn->UnregisterReceiveCallBack(packet_id, callback);
    }
    Py_RETURN_NONE;
}
// 清空监听时**必须同时清掉重放登记表**。
static void forgetProtocolRegsByKernel(int mode) {   // 0=全部, 1=kernel, 2=user
    std::vector<PyObject*> to_release;
    {
        std::lock_guard<std::mutex> lock(g_pendingRegMutex);
        for (auto it = g_pendingRegs.begin(); it != g_pendingRegs.end();) {
            const bool hit = (mode == 0) || (mode == 1 ? it->isKernel : !it->isKernel);
            if (hit) {
                if (it->callback) to_release.push_back(it->callback);
                it = g_pendingRegs.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (PyObject* cb : to_release) {
        Py_DECREF(cb);   // 锁外释放：__del__ 可能重入
    }
}

static PyObject* clear_all_protocol_event(PyObject* self, PyObject* args) {
    std::shared_ptr<ConnectInstance> conn = get_connect_or_null();
    if (!conn) { SetNotReadyError(); return NULL; }
    conn->ClearAllEvent();
    forgetProtocolRegsByKernel(0);
    Py_RETURN_NONE;
}
static PyObject* clear_all_kernel_protocol_event(PyObject* self, PyObject* args) {
    std::shared_ptr<ConnectInstance> conn = get_connect_or_null();
    if (!conn) { SetNotReadyError(); return NULL; }
    conn->ClearKernelEvent();
    forgetProtocolRegsByKernel(1);
    Py_RETURN_NONE;
}
static PyObject* clear_all_user_protocol_event(PyObject* self, PyObject* args) {
    std::shared_ptr<ConnectInstance> conn = get_connect_or_null();
    if (!conn) { SetNotReadyError(); return NULL; }
    conn->ClearUserEvent();
    forgetProtocolRegsByKernel(2);
    Py_RETURN_NONE;
}

// get_transfer_stats() -> dict —— 暴露 PacketBuffer 运行时指标，把「卡顿来自哪里」从猜测
// 变成测量：queued_bytes / queued_segments（持续偏高 = 发送端跟不上）、backpressure_waits、
// backpressure_timeouts（**非 0 即问题信号**）、total_written / total_flushed、thread_pool_size。
static PyObject* get_transfer_stats(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    std::shared_ptr<ConnectInstance> conn = get_connect_or_null();
    if (!conn) {
        SetNotReadyError();
        return NULL;
    }
    PacketBuffer::BufferStats st = conn->getSendBufferStats();
    PyObject* d = PyDict_New();
    if (!d) return NULL;
    // PyDict_SetItemString 不窃取 value 引用 —— 内联构造会让每个值对象泄漏一次。
    // 这里统一走 dict_set_item（写入后归还引用），大数用 "K"(unsigned long long)
    // 传递 size_t，避免被截断。任何一项构造失败只会让该字段缺失（dict_set_item 内清异常）。
    dict_set_item(d, "queued_bytes", PyLong_FromUnsignedLongLong((unsigned long long)st.size));
    dict_set_item(d, "capacity", PyLong_FromUnsignedLongLong((unsigned long long)st.capacity));
    dict_set_item(d, "queued_segments", PyLong_FromUnsignedLongLong((unsigned long long)st.queuedSegments));
    dict_set_item(d, "total_written", PyLong_FromUnsignedLongLong((unsigned long long)st.totalWritten));
    dict_set_item(d, "total_flushed", PyLong_FromUnsignedLongLong((unsigned long long)st.totalFlushed));
    dict_set_item(d, "total_segments", PyLong_FromUnsignedLongLong((unsigned long long)st.totalSegments));
    dict_set_item(d, "backpressure_waits", PyLong_FromUnsignedLongLong((unsigned long long)st.backpressureWaits));
    dict_set_item(d, "backpressure_timeouts", PyLong_FromUnsignedLongLong((unsigned long long)st.backpressureTimeouts));
    // 写入被拒总次数：SettingsCommand 无回执，插件只能靠这个区分「已投递」与「宿主丢弃」。
    dict_set_item(d, "dropped_packets", PyLong_FromUnsignedLongLong((unsigned long long)st.droppedWrites));
    dict_set_item(d, "shutdown", PyBool_FromLong(st.shutdown ? 1 : 0));
    // 只读**已存在**的池：诊断调用不应为此凭空创建 2~8 个常驻工作线程。
    // 未创建时按 0 上报（此时也确实没有事件线程在工作）。
    const EventWorkerPool* pool = EventWorkerPool::existingInstance();
    dict_set_item(d, "event_pool_threads",
        PyLong_FromUnsignedLongLong(pool ? (unsigned long long)pool->threadCount() : 0ULL));
    // 事件队列的拥塞度：插件靠这三个数判断「我跟不上了」，而不是等宿主丢任务才后知后觉。
    dict_set_item(d, "event_pool_queued_tasks",
        PyLong_FromUnsignedLongLong(pool ? (unsigned long long)pool->queuedTaskCount() : 0ULL));
    dict_set_item(d, "event_pool_queued_bytes",
        PyLong_FromUnsignedLongLong(pool ? (unsigned long long)pool->queuedByteCount() : 0ULL));
    dict_set_item(d, "event_pool_dropped",
        PyLong_FromUnsignedLongLong(pool ? (unsigned long long)pool->droppedCount() : 0ULL));
    dict_set_item(d, "event_pool_coalesced",
        PyLong_FromUnsignedLongLong(pool ? (unsigned long long)pool->coalescedCount() : 0ULL));
    return d;
}

// B4：区分「未进游戏（主菜单/未登录）」与「进过游戏后断线」。
// 判据只看连接与会话状态，不看 positionAvailable —— 刚写过本地坐标时它必然为假（A1）。
static PyObject* engine_is_in_game(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    ClientInstance* ci = g_client_instance;
    const bool inGame = ci && ci->WasInGameThisSession() && ci->IsAlive();
    return PyBool_FromLong(inGame ? 1 : 0);
}

// B3：取值类接口（get_pot_* / get_head_* 等）返回 None 之前，插件可用本函数判断
// 「是不是还没就绪」。判据：CI 存在、连接存活、且 LocalPlayer 已拿到服务端状态快照。
// 刻意不要求 positionAvailable —— 那是「服务端确认过坐标」，与「能否取值」是两件事。
static PyObject* engine_is_ready(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    ClientInstance* ci = g_client_instance;
    bool ready = false;
    if (ci && ci->IsAlive()) {
        if (LocalPlayer* lp = ci->getLocalPlayer()) ready = lp->GetSnapshot().available;
    }
    return PyBool_FromLong(ready ? 1 : 0);
}

static PyMethodDef EngineMethods[] = {
    {"get_mcp_load_config", get_mcp_load_config, METH_NOARGS, "get mcp config"},
    {"get_transfer_stats", get_transfer_stats, METH_NOARGS, "Get packet buffer / thread pool runtime stats as a dict (for diagnosing stutter)."},
    {"rpc", rpc, METH_VARARGS, "Send netease rpc."},
    {"settingscommand", settingscommand, METH_VARARGS, "Send command."},
    {"settingscommand_batch", settingscommand_batch, METH_VARARGS,
     "settingscommand_batch(list[str]) -> int（实际投递条数；背压/断线时提前返回已投递数）"},
    {"register", engine_register, METH_VARARGS, "Register an event handler function, which must accept an array parameter."},

    {"register_protocol_event", register_protocol_event, METH_VARARGS, "***"},
    {"unregister_protocol_event", unregister_protocol_event, METH_VARARGS,
     "Unregister a protocol event handler registered by register_protocol_event(packet_id, callback)."},
    {"register_structured_protocol_event", register_structured_protocol_event, METH_VARARGS,
     "Register callback(packet_event) for a structured protocol event."},
    {"clear_all_protocol_event", clear_all_protocol_event, METH_NOARGS, "***"},
    {"clear_all_kernel_protocol_event", clear_all_kernel_protocol_event, METH_NOARGS, "***"},
    {"clear_all_user_protocol_event", clear_all_user_protocol_event, METH_NOARGS, "***"},

    {"register_kernel_event", register_kernel_event, METH_VARARGS, "***"},
    {"unregister", engine_unregister, METH_VARARGS, "Unregister an event handler function."},
    {"is_registered", engine_is_registered, METH_VARARGS, "Check if an event handler is registered."},
    {"get_event_handler_count", engine_get_event_handler_count, METH_VARARGS, "Get handler count for specific event."},
    {"get_events_info", engine_get_events_info, METH_NOARGS, "Get all registered events information."},
    {"trigger", engine_trigger, METH_VARARGS, "Trigger event (for testing)"},
    {"get_handler_count", engine_get_handler_count, METH_NOARGS, "Get the number of event handlers."},
    {"cleanup_all", engine_cleanup, METH_NOARGS, "Clear all event handlers."},
    {"cleanup_user", engine_user_cleanup, METH_NOARGS, "Clear all event handlers."},
    {"cleanup_kernel", engine_kernel_cleanup, METH_NOARGS, "Clear all event handlers."},
    {"message", message, METH_VARARGS, "Send game text packet."},
    {"command", command, METH_VARARGS, "Send game command request packet."},
    {"command_guid", command_guid, METH_VARARGS, "Send game command request packet."},
    {"send", send_binary, METH_VARARGS, "send to server binary data."},
    {"do_login", do_login, METH_NOARGS, "ntunisdk login."},
    {"system", system_cmd, METH_VARARGS, "execute windows cmd."},
    {"exit", exit_process, METH_VARARGS, "exit process."},
    {"quit", quit_process, METH_VARARGS, "quit(message='', flush_timeout_ms=500) -> bool — 优雅离服(发 Disconnect(5)后拆线；不退出进程)"},
    {"get_server_ip", get_server_ip, METH_VARARGS, "getip"},
    {"get_server_port", get_server_port, METH_VARARGS, "getport"},
    {"get_server_sid", get_server_sid, METH_VARARGS, "getsid"},
    {"command_update", command_update, METH_VARARGS, "set command block"},
    {"getBlockNameByRuntimeId", get_block_name, METH_VARARGS, "Resolve a block runtime id (palette hash) to {name, states}; None if unknown."},
    {"getparams", getparams, METH_VARARGS, "get program start param"},

    {"get_subchunk_blocks", get_subchunk_blocks, METH_VARARGS, "Request subchunks, return [{x,y,z,name,states,hash}]; optional names/positions filters"},
    {"get_entity_runtime_id", get_entity_runtime_id, METH_NOARGS, ""},
    {"get_auth_input", get_auth_input, METH_NOARGS, ""},
    {"disabled_auth_input", disabled_auth_input, METH_NOARGS, ""},
    {"enable_auth_input", enable_auth_input, METH_NOARGS, ""},
    {"is_in_game", engine_is_in_game, METH_NOARGS,
     "is_in_game() -> bool — 本会话进过游戏且连接仍存活（用于区分「未就绪」与「已断线」）"},
    {"is_ready", engine_is_ready, METH_NOARGS,
     "is_ready() -> bool — 客户端可读取本机状态（连接存活且已拿到服务端状态快照）；不要求坐标已被服务端确认"},
    {"respawn", respawn, METH_VARARGS, ""},

    {NULL, NULL, 0, NULL}
};

// Module init (Python 3)
static struct PyModuleDef engine_module = { PyModuleDef_HEAD_INIT, "engine", NULL, -1, EngineMethods };
PyMODINIT_FUNC PyInit_engine(void) {
    PyObject* module = PyModule_Create(&engine_module);
    if (!module) return NULL;
    // 分文件接口：各自带 PyMethodDef 表，注册到已创建的模块对象上。
    if (EngineRegisterQueryMethods(module) != 0) {
        Py_DECREF(module);
        return NULL;
    }
    if (EngineRegisterCommandMethods(module) != 0) {
        Py_DECREF(module);
        return NULL;
    }
    if (EngineRegisterContainerMethods(module) != 0) {
        Py_DECREF(module);
        return NULL;
    }
    if (EngineRegisterMovementMethods(module) != 0) {
        Py_DECREF(module);
        return NULL;
    }
    return module;
}

static PyObject*
raknet_get_client(PyObject* self, PyObject* args)
{
    ClientInstance* inst = new ClientInstance();
    if (!inst) {
        PyErr_SetString(PyExc_MemoryError, "Failed to allocate RakNet instance");
        return NULL;
    }

    // PyCapsule_New 失败时返回 NULL 且带异常。若直接 return，刚 new 出来的
    // ClientInstance 既没交给 capsule 也没被 delete，且连析构器都没注册 —— 整个对象泄漏。
    PyObject* cap = PyCapsule_New(inst, "client", NULL);
    if (!cap) {
        delete inst;
        return NULL;
    }
    return cap;
}
/*
static PyObject*
raknet_get_port_ip(PyObject* self, PyObject* args)
{
    PyObject* py_inst;
    if (!PyArg_ParseTuple(args, "O", &py_inst)) {
        return NULL;
    }

    RakNetInstance* inst = (RakNetInstance*)PyCapsule_GetPointer(py_inst, "client");
    if (!inst) {
        PyErr_SetString(PyExc_ValueError, "Invalid RakNet instance");
        return NULL;
    }

    return Py_BuildValue("is", inst->port, inst->server_ip);
}
*/
/*
static PyObject*
raknet_set_port_ip(PyObject* self, PyObject* args)
{
    PyObject* py_inst;
    int port;
    char* server_ip;

    if (!PyArg_ParseTuple(args, "Ois", &py_inst, &port, &server_ip)) {
        return NULL;
    }

    RakNetInstance* inst = (RakNetInstance*)PyCapsule_GetPointer(py_inst, "client");
    if (!inst) {
        PyErr_SetString(PyExc_ValueError, "Invalid RakNet instance");
        return NULL;
    }

    inst->port = port;
    free(inst->server_ip);          // 先释放旧 IP
    inst->server_ip = strdup(server_ip);

    Py_RETURN_NONE;
}
*/
/*
static PyObject*
raknet_delete(PyObject* self, PyObject* args)
{
    PyObject* py_inst;
    if (!PyArg_ParseTuple(args, "O", &py_inst)) {
        return NULL;
    }

    RakNetInstance* inst = (RakNetInstance*)PyCapsule_GetPointer(py_inst, "client");
    if (!inst) {
        PyErr_SetString(PyExc_ValueError, "Invalid RakNet instance");
        return NULL;
    }

    free(inst->server_ip);
    free(inst);

    PyCapsule_SetPointer(py_inst, NULL);

    Py_RETURN_NONE;
}
*/

static PyObject*
disconnect(PyObject* self, PyObject* args)
{
    PyObject* py_inst;

    if (!PyArg_ParseTuple(args, "O", &py_inst)) {
        return NULL;
    }

    ClientInstance* inst = (ClientInstance*)PyCapsule_GetPointer(py_inst, "client");
    if (!inst) {
        PyErr_SetString(PyExc_ValueError, "Invalid RakNet instance");
        return NULL;
    }
    inst->disconnect();

    Py_RETURN_NONE;
}
static PyObject*
startUp(PyObject* self, PyObject* args)
{
    PyObject* py_inst;
    char* MD5Token;
    Py_ssize_t length;
    char* DisplayName;
    char* UserID;
    char* EngineVersion;
    char* PatchVersion;
    char* AuthServerUrl;
    char* NeteaseServerID;
    char* ServerIP;
    int port;
    if (!PyArg_ParseTuple(args, "Oy#sssssssi", &py_inst, &MD5Token, &length,
        &DisplayName, &UserID, &EngineVersion, &PatchVersion,
        &AuthServerUrl, &ServerIP, &NeteaseServerID, &port)) {
        return NULL;
    }

    ChainPair Pair;
    Pair.AuthServerUrl = AuthServerUrl;
    Pair.DisplayName = DisplayName;
    Pair.EngineVersion = EngineVersion;
    Pair.PatchVersion = PatchVersion;
    // MD5Token 是**变长** bytes（stub 声明 `md5_token: bytes`，格式串用 `y#` 并已取到
    // `length`）。原实现写死 `std::string(MD5Token, 16)`：比 16 短会越界读，比 16 长会
    // 静默截断 ⇒ 动态 token 签名算错。改按实际长度构造。
    Pair.MD5Token.assign(MD5Token, static_cast<size_t>(length));
    Pair.UserID = UserID;
    Pair.NeteaseServerID = NeteaseServerID;

    ClientInstance* inst = (ClientInstance*)PyCapsule_GetPointer(py_inst, "client");
    if (!inst) {
        PyErr_SetString(PyExc_ValueError, "Invalid Client instance");
        return NULL;
    }

    LoginSession session = LoginAuth::Login(Pair, ConfigLoader::SkinData);
    if (!session.valid()) {
        SetApiError(ApiClientError, "Login failed");
        return NULL;
    }
    inst->startUp(std::move(session), ServerIP, port);

    Py_RETURN_NONE;
}
static PyObject*
client_delete(PyObject* self, PyObject* args)
{
    PyObject* py_inst;
    if (!PyArg_ParseTuple(args, "O", &py_inst)) {
        return NULL;
    }

    ClientInstance* inst = (ClientInstance*)PyCapsule_GetPointer(py_inst, "client");
    if (!inst) {
        PyErr_SetString(PyExc_ValueError, "Invalid RakNet instance");
        return NULL;
    }
    inst->disconnect();
    delete inst;

    PyCapsule_SetPointer(py_inst, NULL);

    Py_RETURN_NONE;
}

static PyMethodDef RakNetMethods[] = {
    {"get_client",  raknet_get_client, METH_NOARGS, "Create a new Client instance"},
    {"startUp", startUp, METH_VARARGS, ""},
    {"disconnect", disconnect, METH_VARARGS, ""},
    {"delete",      client_delete,      METH_VARARGS, "Destroy Client instance"},
    {NULL, NULL, 0, NULL}
};

// Module init (Python 3)
static struct PyModuleDef _client_module = { PyModuleDef_HEAD_INIT, "_client", NULL, -1, RakNetMethods };
PyMODINIT_FUNC PyInit__client(void)
{
    return PyModule_Create(&_client_module);
}

class ClientInstancePythonWrapper
{
public:
    static void startUp(std::string MD5Token,
        std::string DisplayName,
        std::string UserID,
        std::string EngineVersion,
        std::string PatchVersion,
        std::string AuthServerUrl,
        std::string NeteaseServerID,
        std::string ServerIP,
        int port)
    {
        ChainPair Pair;
        Pair.AuthServerUrl = AuthServerUrl;
        Pair.DisplayName = DisplayName;
        Pair.EngineVersion = EngineVersion;
        Pair.PatchVersion = PatchVersion;
        Pair.MD5Token = MD5Token;
        Pair.UserID = UserID;
        Pair.NeteaseServerID = NeteaseServerID;

        LoginSession session = LoginAuth::Login(Pair, ConfigLoader::SkinData);
        if (!session.valid()) {
            LOG(LOG_ERROR, "[ClientInstancePythonWrapper] Login failed");
            return;
        }

        // 先摘指针再断开/释放：其他线程从这一刻起只会读到 nullptr，而不是
        // 「正在 disconnect 的对象」或已释放内存。仍在用本对象做事的线程
        // （持有 Lease 的 engine.* 调用）由 retire 推迟到它们归还后再析构。
        g_client_uninstall();
        ClientInstance* fresh = new ClientInstance();
        g_client_install(fresh);
        fresh->startUp(std::move(session), ServerIP, port);
    }

    static void disconnect()
    {
        // 摘指针 -> disconnect -> 退役，三步都在 g_client_uninstall() 内完成。
        // 不要在外部「判断非空 -> delete」：那把「读指针 + 加租约」的两段式窗口留在
        // 了别的调用点上，正是本函数原先的缺陷来源。
        g_client_uninstall();
    }
};

#include <pybind11/pybind11.h>

namespace py = pybind11;

PYBIND11_MODULE(client_instance, m) {
    m.def("startUp", &ClientInstancePythonWrapper::startUp);
    m.def("disconnect", &ClientInstancePythonWrapper::disconnect);
}
