#pragma once
#include <atomic>
#include <functional>
#include <vector>
#include <memory>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <utility>
#include <shared_mutex>
#include <mutex>
#include <string>
#include "PyEventHandler.h"
#include "Packets/PacketBase.h"   // IsMergeableStatePacket()：状态类包按 ID 合并

// 派发载荷池：每个带 Python 监听的包原先都 make_shared<const string>(data) 一次，
// 包体可达数十 KB，等于每包一次 malloc + free。这里复用 string 对象，
// 删除器在最后一份引用消失时把对象收回池（池是函数内静态，进程生命周期）。
// 载荷是 const 的只读共享，收回池前不会再有读者，故可安全复用。
namespace payload_pool_detail {
struct StringPool {
    std::mutex m;
    std::vector<std::string*> free;
    size_t bytes = 0;
};
constexpr size_t kMaxFreeCount = 64;
constexpr size_t kMaxFreeBytes = 32ULL * 1024 * 1024;

// 故意不做析构清理：池的生命周期等于进程，退出阶段还有 detached 线程在跑，
// 让操作系统回收比操心静态析构顺序更安全。
inline StringPool& pool() {
    static StringPool* p = new StringPool();
    return *p;
}
}  // namespace payload_pool_detail

inline std::shared_ptr<const std::string> makeSharedPayload(const std::string& data) {
    using namespace payload_pool_detail;
    std::string* s = nullptr;
    {
        StringPool& p = pool();
        std::lock_guard<std::mutex> g(p.m);
        if (!p.free.empty()) {
            s = p.free.back();
            p.free.pop_back();
            p.bytes -= s->capacity();
        }
    }
    if (!s) s = new std::string();
    s->assign(data);

    return std::shared_ptr<const std::string>(s, [](const std::string* raw) {
        std::string* mp = const_cast<std::string*>(raw);
        {
            StringPool& p = pool();
            std::lock_guard<std::mutex> g(p.m);
            if (p.free.size() < kMaxFreeCount && p.bytes + mp->capacity() <= kMaxFreeBytes) {
                p.bytes += mp->capacity();
                p.free.push_back(mp);
                return;
            }
        }
        delete mp;
    });
}

class ConnectInstance;  // 前置声明（原写法 "extern class X;" 是无效的 extern，MSVC C4091）
class PythonWrapperCallback
{
public:
    PythonWrapperCallback() = default;
    ~PythonWrapperCallback() = default;

    // priority 维度（M16，对照 ToolDelta/internal/packet_handler.py:14-88 的契约）：
    // 契约三要素里本工程只取前两条 —— 第三条「回调返回真值即阻断」要求同步拿到回调
    void registerEventHandler(uint32_t sid, PyEventHandler handler, int priority = 0) {
        // 写锁：注册发生在 Python 线程（持 GIL），与接收线程的读并发，
        // 此前无锁并发读写 unordered_map（rehash 与 find 竞争）是未定义行为
        std::unique_lock<std::shared_mutex> lock(m_mtx);
        // 登记包 ID：批量派发路径（invokeHandlersSnapshot -> ProtocolBatchDispatchTask）
        // 不携带包 ID，结构化回调（register_structured_protocol_event）需要它才能构造 ProtocolEvent。
        handler.setPacketId(sid);
        handler.setPriority(priority);
        eventHandlers[sid][priority].push_back(
            std::make_shared<PyEventHandler>(std::move(handler)));
        // 无监听者短路标志（性能）：注册后必有监听者，置位。
        m_hasAnyHandler.store(true, std::memory_order_relaxed);
    }

    // 按回调对象身份从活动连接注册表移除（插件热重载/卸载用）。
    // 调用方须持 GIL；写锁保证与接收线程快照并发安全。
    bool unregisterEventHandler(uint32_t sid, PyObject* callback) {
        if (callback == nullptr) return false;
        std::unique_lock<std::shared_mutex> lock(m_mtx);
        auto it = eventHandlers.find(sid);
        if (it == eventHandlers.end()) return false;
        bool removed = false;
        for (auto git = it->second.begin(); git != it->second.end(); ) {
            auto& handlers = git->second;
            for (auto vit = handlers.begin(); vit != handlers.end(); ) {
                if ((*vit)->handleForBatch() == callback) {
                    vit = handlers.erase(vit);
                    removed = true;
                } else {
                    ++vit;
                }
            }
            if (handlers.empty()) git = it->second.erase(git);
            else ++git;
        }
        if (it->second.empty()) eventHandlers.erase(it);
        if (removed) {
            m_hasAnyHandler.store(!eventHandlers.empty(), std::memory_order_relaxed);
        }
        return removed;
    }

    // 快照：一次加锁同时完成「查有无」与「按 priority 降序拼接」。
    // 同一 priority 组内保持**注册先后顺序**（各组的 vector 天然保序）。
    bool trySnapshotHandlers(uint32_t sid,
                             std::vector<std::shared_ptr<PyEventHandler>>& dst) const {
        dst.clear();
        // 无监听者短路（性能）：绝大多数包没有任何 Python 监听者，
        if (!m_hasAnyHandler.load(std::memory_order_relaxed)) {
            return false;
        }
        std::shared_lock<std::shared_mutex> lock(m_mtx);
        auto it = eventHandlers.find(sid);
        if (it == eventHandlers.end() || it->second.empty()) {
            return false;
        }
        // 先按降序累计总数，一次性 reserve —— 避免拼接时反复扩容
        size_t total = 0;
        for (const auto& kv : it->second) total += kv.second.size();
        dst.reserve(total);
        for (auto git = it->second.rbegin(); git != it->second.rend(); ++git) {
            const auto& group = git->second;
            dst.insert(dst.end(), group.begin(), group.end());
        }
        return !dst.empty();
    }

    // 锁外执行回调（与 trySnapshotHandlers 配对使用）：
    //   - GIL：N 次 Ensure/Release -> 1 次，避免把接收线程与 Python 执行串行化 N 次；
    //   - 载荷：N 份整包拷贝 -> 1 份，由所有 handler 通过 shared_ptr 共享。
    void invokeHandlersSnapshot(const std::vector<std::shared_ptr<PyEventHandler>>& snapshot,
                                const std::string& data, uint32_t packetId) {
        if (snapshot.empty()) return;

        // 整包只构造一次（只读共享）
        invokeHandlersSnapshot(snapshot, makeSharedPayload(data), packetId);
    }

    // 共享载荷版：状态类走 submitCoalesced（永不阻塞），其余入队但不阻塞接收线程。
    void invokeHandlersSnapshot(const std::vector<std::shared_ptr<PyEventHandler>>& snapshot,
                                std::shared_ptr<const std::string> shared,
                                uint32_t packetId) {
        if (snapshot.empty()) return;

        // 接收线程零 GIL：只做 shared_ptr 拷贝与一次非阻塞入队。
        bool accepted = false;
        const size_t costBytes = shared ? shared->size() : 0;
        try {
            EventWorkerPool& pool = EventWorkerPool::instance();
            if (IsMergeableStatePacket(packetId)) {
                // 状态类：同 ID 只留最新值（构造时不持 PyObject 引用，覆盖不泄漏）。
                accepted = pool.submitCoalesced(
                    packetId, ProtocolBatchDispatchTask(snapshot, std::move(shared)), costBytes);
            }
            else {
                accepted = pool.submit(   // 不阻塞接收线程，队列满即拒绝
                    ProtocolBatchDispatchTask(snapshot, std::move(shared)), false, costBytes);
            }
        }
        catch (...) {
            Logger::getInstance().log(LOG_ERROR,
                "PythonWrapperCallback: batch dispatch submit threw.");
        }
        if (!accepted) {
            // 未入队：shared_ptr 正常析构；本路径从未 INCREF，无泄漏。
            Logger::getInstance().log(LOG_WARN,
                "PythonWrapperCallback: batch dispatch rejected (queue full or shutting down)");
        }
    }
    void clearUserEvent()   { clearEventsImpl(false); }
    void clearKernelEvent() { clearEventsImpl(true); }

private:
    // clearUserEvent / clearKernelEvent 的唯一实现。
    void clearEventsImpl(bool kernel) {
        Logger::getInstance().logv(LOG_INFO, kernel
            ? "PythonWrapperCallback: clear all kernel events."
            : "PythonWrapperCallback: clear all user events.");
        std::unique_lock<std::shared_mutex> lock(m_mtx);
        for (auto it = eventHandlers.begin(); it != eventHandlers.end(); ) {
            auto& groups = it->second;

            // 清理每个 priority 组内部的 vector
            for (auto git = groups.begin(); git != groups.end(); ) {
                auto& handlers = git->second;
                for (size_t j = 0; j < handlers.size(); ) {
                    if (handlers[j]->isKernel() == kernel) {
                        handlers.erase(handlers.begin() + j);
                    }
                    else {
                        ++j;
                    }
                }
                // 空了就删掉这个 priority 组
                if (handlers.empty()) {
                    git = groups.erase(git);
                }
                else {
                    ++git;
                }
            }

            // 空了就删掉这一项，erase 会返回新迭代器
            if (groups.empty()) {
                it = eventHandlers.erase(it);
            }
            else {
                ++it;
            }
        }
        // 维护短路标志：表可能已被清空（也可能还剩另一类）。
        m_hasAnyHandler.store(!eventHandlers.empty(), std::memory_order_relaxed);
    }

public:
    void clearAllEvent() {
        Logger::getInstance().logv(LOG_INFO, "PythonWrapperCallback: clear all events.");
        std::unique_lock<std::shared_mutex> lock(m_mtx);
        eventHandlers.clear();
        m_hasAnyHandler.store(false, std::memory_order_relaxed);
    }

private:
    // shared_ptr 间接层：快照只需拷贝引用计数，不触发 PyEventHandler 的
    // 且快照必须按序拼接、不能依赖哈希顺序。
    std::unordered_map<uint32_t,
                       std::map<int, std::vector<std::shared_ptr<PyEventHandler>>>>
        eventHandlers;
    mutable std::shared_mutex m_mtx;  // 读多写少：接收线程读 / Python 线程写
    // 无监听者短路标志（性能）：接收热路径的绝大多数包没有任何 Python 监听者，
    std::atomic<bool> m_hasAnyHandler{false};
};
