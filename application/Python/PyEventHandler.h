#pragma once
#include <Python.h>
#include <stdarg.h>
#include <string>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <atomic>
#include <memory>
#include <queue>
#include <vector>
#include <cstdint>
#include "Logger.h"
#include "EventWorkerPool.h"     // 全局事件工作线程池（替代每 handler 一线程）

#ifdef _WIN32
#include <windows.h>
#endif

// 结构化协议事件构造函数（实现见 PythonAPI/StructuredProtocol.cpp）。
// 这里只做前置声明，避免把 PythonAPI 的头文件引入到所有包含本文件的 TU。
PyObject* BuildStructuredProtocolEvent(uint32_t packetId, const std::string& payload);

// 协议事件处理器 —— 任务统一提交到 EventWorkerPool（见 EventWorkerPool.h），线程数固定为
// clamp(hardware_concurrency()/2, 2, 8)，与监听器数量解耦；不同插件的回调仍互不阻塞。
// （完整说明见 _comment_backup 同名文件）

// 异步协议事件任务：在工作线程中获取 GIL 后调用 Python 回调。
// submit 时(接收线程)对 callback INCREF 一次（需先获取 GIL），
// operator() 执行后 DECREF 平衡；不使用 lambda(避免编译问题)，用仿函数。
struct ProtocolEventTask {
    PyObject* callback;
    // 载荷用 shared_ptr<const string> 共享：同一个包可能有 N 个 Python 监听者，
    // 整包只构造一次，N 个任务共享同一份只读数据。
    std::shared_ptr<const std::string> data;
    // 结构化事件（register_structured_protocol_event）所需的包 ID。
    // 只有 structured 为 true 时才被使用；普通字节载荷回调忽略它。
    uint32_t packet_id;
    bool structured;

    ProtocolEventTask(PyObject* cb, std::shared_ptr<const std::string> d,
                      uint32_t id, bool is_structured)
        : callback(cb), data(std::move(d)), packet_id(id), structured(is_structured) {}
    // 单发路径兼容：调用方直接给出载荷内容，这里构造一次共享对象
    ProtocolEventTask(PyObject* cb, const std::string& d, uint32_t id, bool is_structured)
        : callback(cb), data(std::make_shared<const std::string>(d)),
          packet_id(id), structured(is_structured) {}
    ProtocolEventTask(PyObject* cb, std::string&& d, uint32_t id, bool is_structured)
        : callback(cb), data(std::make_shared<const std::string>(std::move(d))),
          packet_id(id), structured(is_structured) {}

    void operator()() {
        PyGILState_STATE state = PyGILState_Ensure();
        // 字节载荷回调沿用既有语义：空包体直接丢弃并告警。
        // 结构化载荷不能这么处理 —— 协议里存在合法空包体的包（如 Disconnect），
        // 丢掉就会让 register_structured_protocol_event 静默失联。
        if (!data || (!structured && data->empty())) {
            Logger::getInstance().logv(LOG_ERROR, "PyEventHandler: data is empty.");
            Py_DECREF(callback);
            PyGILState_Release(state);
            return;
        }
        // 结构化转换需要 GIL，因此放到工作线程里做，而不是在接收线程上做。
        PyObject* value = structured
            ? BuildStructuredProtocolEvent(packet_id, *data)
            : PyBytes_FromStringAndSize(data->c_str(), (Py_ssize_t)data->size());
        if (!value) {
            PyErr_Print();
            Py_DECREF(callback);
            PyGILState_Release(state);
            return;
        }
        PyObject* args = PyTuple_New(1);
        // 判空：PyTuple_New 内存不足时返回 NULL，紧接着的 PyTuple_SetItem
        // 不接受 NULL tuple；且 value/callback 的引用必须在此路径归还。
        if (!args) {
            PyErr_NoMemory();
            Py_XDECREF(value);
            Py_DECREF(callback);
            PyGILState_Release(state);
            return;
        }
        // PyTuple_SetItem 窃取 value 的引用（value 由本函数新建，无需额外 INCREF）
        PyTuple_SetItem(args, 0, value);
        PyObject* result = NULL;
        try {
            result = PyObject_CallObject(callback, args);
        }
        catch (...) {
            Logger::getInstance().log(LOG_ERROR, "PyEventHandler: python call object error.");
            PyErr_Print();
        }
        if (result == NULL) {
            PyErr_Print();
        }
        else {
            Py_DECREF(result);
        }
        Py_XDECREF(args);
        Py_DECREF(callback);
        PyGILState_Release(state);
    }
};

class PyEventHandler
{
public:

    // structured = true 时，回调收到的是 BuildStructuredProtocolEvent 构造的结构化事件
    PyEventHandler(PyObject* callable, bool kernel, bool structured = false) {
        handle = nullptr;
        is_kernel = kernel;
        is_structured = structured;
        packet_id = 0;
        priority = 0;
        if (callable == nullptr) {
            Logger::getInstance().logv(LOG_ERROR, "PyEventHandler: callable is null.");
        }
        else
        {
            int code = PyCallable_Check(callable);
            if (code == 0) {
                Logger::getInstance().logv(LOG_ERROR, "PyEventHandler: callable object is invalid.");
                handle = nullptr;
            }
            else
            {
                Py_INCREF(callable);
                handle = callable;
            }
        }
    }
    PyEventHandler(const PyEventHandler& other) {
        handle = other.handle;
        is_kernel = other.is_kernel;
        is_structured = other.is_structured;
        packet_id = other.packet_id;
        priority = other.priority;
        Py_XINCREF(handle);
    }

    PyEventHandler& operator=(const PyEventHandler& other) {
        if (this != &other) {
            Py_XDECREF(handle);
            handle = other.handle;
            is_kernel = other.is_kernel;
            is_structured = other.is_structured;
            packet_id = other.packet_id;
            priority = other.priority;
            Py_XINCREF(handle);
        }
        return *this;
    }

    PyEventHandler(PyEventHandler&& other) noexcept {
        handle = other.handle;
        is_kernel = other.is_kernel;
        is_structured = other.is_structured;
        packet_id = other.packet_id;
        priority = other.priority;
        other.handle = nullptr;
    }

    PyEventHandler& operator=(PyEventHandler&& other) noexcept {
        if (this != &other) {
            Py_XDECREF(handle);
            handle = other.handle;
            is_kernel = other.is_kernel;
            is_structured = other.is_structured;
            packet_id = other.packet_id;
            priority = other.priority;
            other.handle = nullptr;
        }
        return *this;
    }
    ~PyEventHandler() {
        if (handle) {
            // 析构可能发生在不持 GIL 的线程（接收线程的注册表快照释放最后引用）。
            // PyGILState_Ensure 对已持 GIL 的线程可安全重入（clear* 路径）；
            // 解释器已终结（Py_Finalize 后）时直接放弃引用（进程即将退出，泄漏无害）。
            if (Py_IsInitialized()) {
                PyGILState_STATE g = PyGILState_Ensure();
                Py_DECREF(handle);
                PyGILState_Release(g);
            }
            handle = nullptr;
        }
    }
    bool isKernel() const {
        return is_kernel;
    }

    // 由 PythonWrapperCallback::registerEventHandler 在注册时写入：
    // 批量派发路径（invokeHandlersSnapshot -> ProtocolBatchDispatchTask）不携带包 ID，
    // 结构化回调需要它才能构造 ProtocolEvent，故登记在 handler 自身上。
    void setPacketId(uint32_t id) { packet_id = id; }
    uint32_t packetId() const { return packet_id; }

    // 派发优先级（M16）：数值越大越先被派发。由 PythonWrapperCallback::registerEventHandler
    // 派发本身不再重排（顺序在快照阶段就已定好）。
    void setPriority(int p) { priority = p; }
    // 读接口：注册表快照按 priority 降序拼接，但排障时仍需从 handler 自身取回
    // 「这条监听当初是按什么优先级登记的」（例如核对某插件是否被降权）。const，
    // 不做任何同步 —— priority 只在注册瞬间单线程写入一次，之后只读。
    int getPriority() const { return priority; }

    // === 批量派发支持（由 PythonWrapperCallback::invokeHandlersSnapshot 使用）===
    // 约定：调用方对 handleForBatch() 返回的**非空** handle 做 Py_INCREF（须在持 GIL 的
    PyObject* handleForBatch() const { return handle; }

    // 结构化标志。批量装配子任务时需要它来决定子任务是走结构化事件构造
    // （BuildStructuredProtocolEvent）还是原始字节载荷。
    bool isStructured() const { return is_structured; }

    // 归还「批量 INCREF 阶段」加上的那一次引用。
    void releaseBatchRef() {
        if (handle == nullptr) return;
        if (Py_IsInitialized()) {
            PyGILState_STATE g = PyGILState_Ensure();
            Py_DECREF(handle);
            PyGILState_Release(g);
        }
    }
private:
    PyObject* handle;
    bool is_kernel;
    bool is_structured;
    uint32_t packet_id;
    // 派发优先级（M16）：默认 0（插件默认值，与 ToolDelta 一致）。
    int priority;
};

// 批量派发任务（接收线程零 GIL 版）：
// 队列、由同样的工作线程执行，故事件顺序/并发/失败回滚语义与原实现完全一致。
struct ProtocolBatchDispatchTask {
    std::vector<std::shared_ptr<PyEventHandler>> handlers;
    std::shared_ptr<const std::string> data;

    ProtocolBatchDispatchTask(const std::vector<std::shared_ptr<PyEventHandler>>& hs,
                              std::shared_ptr<const std::string> d)
        : handlers(hs), data(std::move(d)) {}

    void operator()() {
        if (handlers.empty()) return;

        // 阶段一：一次 GIL 内完成全部 handler 的 INCREF（纯引用计数，无 GIL 切换），
        // 顺带数出「句柄非空」的有效 handler 数 —— 它决定阶段二走单发还是批量。
        size_t usable = 0;
        PyGILState_STATE state = PyGILState_Ensure();
        for (auto& handler : handlers) {
            PyObject* cb = handler->handleForBatch();
            if (cb != nullptr) {
                Py_INCREF(cb);
                ++usable;
            }
        }
        PyGILState_Release(state);
        if (usable == 0) return;

        // 阶段二：提交子任务。
        // 提交本身不触碰 Python 对象，故在 GIL 外进行；结构化 handler 从自身取
// （完整说明见 _comment_backup 同名文件）
        if (usable == 1) {
            for (auto& handler : handlers) {
                PyObject* cb = handler->handleForBatch();
                if (cb == nullptr) continue;   // 与阶段一同款跳过，未额外 INCREF
                bool submitted = false;
                try {
                    submitted = EventWorkerPool::instance().submit(
                        ProtocolEventTask(cb, data, handler->packetId(), handler->isStructured()));
                }
                catch (...) {
                    Logger::getInstance().log(LOG_ERROR,
                        "ProtocolBatchDispatchTask: single dispatch threw.");
                }
                if (!submitted) {
                    // 任务未被接受：归还阶段一加上的引用（失败路径不会执行任务）
                    handler->releaseBatchRef();
                }
                break;                        // 只有一个有效 handler
            }
            return;
        }

        // 多监听者：装配全部子任务后**整批一次入队**。
        // 个线程，等于直接吃掉事件处理吞吐。语义逐条等价（同一队列、同一入队顺序、
        std::vector<std::function<void()>> tasks;
        size_t accepted = 0;
        try {
            tasks.reserve(handlers.size());
            for (auto& handler : handlers) {
                PyObject* cb = handler->handleForBatch();
                if (cb == nullptr) continue;   // 与阶段一同款跳过，未额外 INCREF
                tasks.emplace_back(ProtocolEventTask(
                    cb, data, handler->packetId(), handler->isStructured()));
            }
            if (!tasks.empty()) {
                accepted = EventWorkerPool::instance().submitBatch(std::move(tasks));
            }
        }
        catch (...) {
            // 装配（vector 扩容）或提交抛异常：视为整批未入队，
            // 下面按 accepted == 0 全额归还引用。
            Logger::getInstance().log(LOG_ERROR,
                "ProtocolBatchDispatchTask: batch dispatch threw.");
            accepted = 0;
        }

        // 未入队的那部分必须归还阶段一加上的引用，否则每次被拒事件泄漏一个回调对象引用。
        // ⚠ 不能用 accepted 直接当 handlers 的下标：tasks 跳过了句柄为空的 handler，
        //   故按「句柄非空」判据沿 handlers 顺序重数一遍与之对齐。
        if (accepted < usable) {
            size_t idx = 0;
            for (auto& handler : handlers) {
                if (handler->handleForBatch() == nullptr) continue;
                if (idx >= accepted) {
                    handler->releaseBatchRef();
                }
                ++idx;
            }
        }
    }
};
