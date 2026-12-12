#pragma once
// GilGuard —— 从「非 Python 线程」调用 CPython C API 的 RAII 卫兵。
// 插件 load/unload/reload 跑在本地线程（网络回调/main/监视），tstate 为 NULL 时直接
// 调 PyImport_* 会崩（症状：onStartGame 尾部 load_all_plugins 无声退出）。
// 语义：解释器未初始化 ⇒ 整体跳过；已持 GIL ⇒ 不重复获取；构造/析构严格配对。
// ⚠ 必须 Py_IsInitialized() 在前、PyGILState_Check() 在后，顺序反了会崩。
// 用法：函数体第一行 GilGuard gil;

#include <Python.h>

namespace PluginManager {

class GilGuard {
public:
    GilGuard() : m_state(PyGILState_LOCKED), m_active(false) {
        // ⚠ 短路顺序：先 IsInitialized，再 Check（后者在未初始化时会崩）。
        if (Py_IsInitialized() && !PyGILState_Check()) {
            m_state = PyGILState_Ensure();
            m_active = true;
        }
    }

    ~GilGuard() {
        if (m_active) PyGILState_Release(m_state);
    }

    // 本卫兵是否真的获取了 GIL（解释器未初始化或本线程已持锁时为 false）。
    bool active() const { return m_active; }

    GilGuard(const GilGuard&) = delete;
    GilGuard& operator=(const GilGuard&) = delete;

private:
    PyGILState_STATE m_state;
    bool m_active;
};

} // namespace PluginManager
