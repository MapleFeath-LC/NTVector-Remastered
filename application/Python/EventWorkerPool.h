#pragma once
// EventWorkerPool —— 全局共享的事件工作线程池
// - 池用 detach 生命周期，**不在持 GIL 的线程里 join**，避免 ABBA 死锁。

#include <functional>
#include <queue>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
#include <unordered_map>

#include "Logger.h"
#include "platform/PlatformThread.h"   // 跨平台线程优先级提升

#ifdef _WIN32
#include <windows.h>
#endif

class EventWorkerPool {
public:
    // 队列内存上限（字节）。取值依据：本服实测包体 p99 = 29 KB、max = 398 KB；
    // 64 MB 意味着最坏情况下还能容 168 个 398 KB 的区块包，而正常负载（p50 = 12 B）
    // 可容 62 万条 —— 既不会因为正常突发撞上限，又能在插件真卡死时把内存钉住。
    static constexpr size_t kMaxQueuedBytes = 64ull * 1024 * 1024;

    // 条数上限：只作结构开销兜底（deque 节点 + std::function 每条约 100 字节）。
    // 真正生效的是 kMaxQueuedBytes；两者取先撞上的那个。
    static constexpr size_t kMaxQueuedTasks = 65536;

    // 队列满时提交方最多等待多久。超过则放弃本次提交并计数。
    // 200ms 量级：足以让工作线程消化掉一个任务（回调通常远快于此），
    // 又不会让接收线程在异常情况下长时间失去响应。
    static constexpr int kSubmitTimeoutMs = 200;

    static EventWorkerPool& instance() {
        // 快路径：实例已存在时直接返回。原实现每次调用都做一次原子 store，
        // 而本函数在「每个有 Python 监听者的包」上都会调用一次，属纯重复写。
        if (EventWorkerPool* existing = s_instance.load(std::memory_order_acquire)) {
            return *existing;
        }
        // ⚠ 刻意**不析构**（裸 new，进程结束前不 delete）。
        static EventWorkerPool* pool = new EventWorkerPool();
        s_instance.store(pool, std::memory_order_release);
        return *pool;
    }

    // 返回**已存在**的实例，尚未创建时返回 nullptr（不触发创建）。
    // 供 atexit 使用：进程可能在「连初始化都没走到」的早期路径上退出
    // （配置校验失败等），那里用 instance() 会平白起 2~8 个线程再立刻关掉。
    static EventWorkerPool* existingInstance() {
        return s_instance.load(std::memory_order_acquire);
    }

    // 提交任务。返回 false 表示任务**未被接受**（进程收尾中，或队列满且等待超时）。
    // 调用方收到 false 时**必须自行回滚**任务携带的引用/资源（失败路径不会调用 task）。
    bool submit(std::function<void()> task, bool blockWhenFull = true, size_t costBytes = 0) {
        bool queued = false;
        bool droppedFull = false;      // 因「队列满」被丢弃（区别于收尾丢弃）
        bool needWake = false;         // 提交时是否真有工作线程在等（避免空唤醒）
        size_t queueDepth = 0;
        size_t queueBytes = 0;
        {
            std::unique_lock<std::mutex> lock(m_mtx);
            if (ensureSpaceLocked(lock, blockWhenFull, costBytes)) {
                m_tasks.push_back(Entry{ std::move(task), costBytes });
                m_queuedBytes += costBytes;
                queued = true;
                needWake = m_idleWorkers.load(std::memory_order_relaxed) > 0;
            }
            else {
                // 收尾丢弃（m_stop）不计入「满队列」诊断，保持与改造前 submit() 的口径一致。
                droppedFull = !m_stop.load();
                if (droppedFull) {
                    queueDepth = m_tasks.size();
                    queueBytes = m_queuedBytes + m_slotBytes;
                }
            }
        }
        if (queued) {
            // 没有空闲线程时不必唤醒：忙碌的工作线程跑完当前任务回到循环顶部，
            // 谓词（队列非空）会立刻成立并直接取走任务。
            if (needWake) {
                m_cv.notify_one();
            }
            return true;
        }
        if (droppedFull) {
            // 日志移到锁外：Logger::log 内部要取自己的互斥量并写 std::cout，
            // ⚠ 限流：队列满期间事件仍在高频到达，逐条 WARN 会把「队列满」本身
            const uint64_t dropped =
                m_droppedTasks.fetch_add(1, std::memory_order_relaxed) + 1;
            if (claimDropLogSlot()) {
                LOG(LOG_WARN, "[EventWorkerPool] task queue full (", queueDepth,
                    " tasks / ", queueBytes, " bytes), dropped a task (total dropped: ",
                    dropped, ")");
            }
        }
        return false;
    }

    // 提交一个**可合并**任务：同一个 mergeKey 的旧任务若尚未开始执行，就被本次替换。
    bool submitCoalesced(uint32_t mergeKey, std::function<void()> task, size_t costBytes = 0) {
        bool needWake = false;
        bool pushPump = false;
        size_t pumpBytes = 0;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (m_stop.load()) return false;

            CoalesceSlot& slot = m_slots[mergeKey];
            if (slot.task) {
                // 覆盖：旧任务从未被执行过，直接销毁即可（不持有 Python 引用）。
                m_coalescedTasks.fetch_add(1, std::memory_order_relaxed);
            }
            slot.task = std::move(task);
            m_slotBytes -= slot.bytes;
            slot.bytes = costBytes;
            m_slotBytes += costBytes;

            if (!slot.queued) {
                slot.queued = true;
                pushPump = true;
                // 泵任务本身不占载荷内存（载荷记在 m_slotBytes 上），但占一个队列节点。
                pumpBytes = 0;
                m_tasks.push_back(Entry{ CoalescePump{ this, mergeKey }, pumpBytes });
                m_queuedBytes += pumpBytes;
                needWake = m_idleWorkers.load(std::memory_order_relaxed) > 0;
            }
        }
        if (pushPump && needWake) {
            m_cv.notify_one();
        }
        return true;
    }

    // 批量提交：一次加锁把整批任务推入队列。
    // 调用方必须对 [accepted, size) 区间的任务自行回滚其携带的引用/资源 ——
    size_t submitBatch(std::vector<std::function<void()>> tasks, bool blockWhenFull = true,
                       size_t costBytes = 0) {
        const size_t total = tasks.size();
        if (total == 0) return 0;

        size_t accepted = 0;
        bool needWake = false;
        {
            std::unique_lock<std::mutex> lock(m_mtx);
            // 进程收尾阶段丢弃整批（与 submit 的单发语义一致）
            if (m_stop) return 0;

            for (auto& task : tasks) {
                // 载荷成本先按 0 记，整批结束后统一记到**最后**一个被接受的条目上：
                // * 不能每个条目都记 —— N 个 handler 共享同一份 shared_ptr payload，
                if (!ensureSpaceLocked(lock, blockWhenFull, costBytes)) {
                    // 收尾中或等待超时：如实停止接受，剩余任务交回调用方回滚。
                    break;
                }
                // S50：入队本质上是 deque 分配，可能抛 std::bad_alloc。
                // 异常绝不能穿出本函数：调用方（engine 的批量派发）收到异常时
                try {
                    m_tasks.push_back(Entry{ std::move(task), 0 });
                }
                catch (...) {
                    break;
                }
                ++accepted;
            }
            if (accepted > 0 && costBytes > 0) {
                // 持锁区间内没有工作线程能出队（出队要同一把锁），
                // 故末尾的 accepted 个条目必然是本次推入的那一批。
                m_tasks.back().bytes = costBytes;
                m_queuedBytes += costBytes;
            }
            // 与 submit() 同口径：只有确有工作线程在等时才需要唤醒（忙碌线程回到
            // 循环顶部会自行看到队列非空）。
            needWake = accepted > 0 && m_idleWorkers.load(std::memory_order_relaxed) > 0;
        }

        // 唤醒放在锁外（与 submit 同口径）：持锁唤醒会让被唤醒者立刻阻塞在锁上。
        // ⚠ 只唤醒**一个**：其余任务由工作线程在 run() 里「接力」唤醒
        if (needWake) {
            m_cv.notify_one();
        }

        if (accepted < total) {
            // 收尾丢弃（m_stop）不记日志：提交方在退出路径上本就不应再产生任务。
            if (!m_stop.load()) {
                const uint64_t dropped =
                    m_droppedTasks.fetch_add(total - accepted, std::memory_order_relaxed)
                    + (total - accepted);
                // 与 submit() 同款限流：每自然秒最多一条（见 submit 的说明）。
                if (claimDropLogSlot()) {
                    LOG(LOG_WARN, "[EventWorkerPool] task queue full (", queuedTaskCount(),
                        " tasks / ", queuedByteCount(), " bytes), batch dropped ",
                        total - accepted, "/", total,
                        " (total dropped: ", dropped, ")");
                }
            }
        }
        return accepted;
    }

    // 供诊断：当前池内线程数
    size_t threadCount() const { return m_threadCount; }

    // 供诊断：当前待处理任务数
    size_t queuedTaskCount() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_tasks.size();
    }

    // 供诊断：当前待处理任务占用的载荷字节（含合并槽位里还没被取走的最新值）
    size_t queuedByteCount() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_queuedBytes + m_slotBytes;
    }

    // 供诊断：累计因队列满被丢弃的任务数（不含收尾丢弃）
    uint64_t droppedCount() const {
        return m_droppedTasks.load(std::memory_order_relaxed);
    }

    // 供诊断：累计被「只留最新值」覆盖掉的旧任务数
    uint64_t coalescedCount() const {
        return m_coalescedTasks.load(std::memory_order_relaxed);
    }

    // 进程收尾：置 m_stop、唤醒所有工作线程、有界等待它们退出。幂等。
    // ⚠ 必须由 atexit 在解释器/静态对象析构**之前**调用。
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (m_stop) {
                return;                       // 幂等：重复调用直接返回
            }
            m_stop = true;
        }
        m_cv.notify_all();        // 唤醒「等任务」的工作线程
        m_cvSpace.notify_all();   // 唤醒「等空间」的提交方

        // 有界等待：正常情况下工作线程立刻从 wait 返回并退出（微秒级）。
        {
            std::unique_lock<std::mutex> lock(m_mtx);
            m_cvStop.wait_for(lock, std::chrono::milliseconds(kShutdownWaitMs),
                [this] { return m_liveWorkers.load(std::memory_order_acquire) == 0; });
        }
    }

private:
    // 收尾时等待工作线程退出的上限。取值依据：正常退出的耗时是微秒级，
    // 2s 只用来兜住「一个正常的 Python 回调刚好在跑」这一情况；
    // 真卡死的任务不应让进程退出无限期挂住。
    static constexpr int kShutdownWaitMs = 2000;

    // 队列条目：任务本体 + 它占用的载荷字节数（出队时按此扣减 m_queuedBytes）。
    struct Entry {
        std::function<void()> task;
        size_t bytes;
    };

    // 合并槽位：同一 mergeKey 只保留最新的一份待执行任务。
    // queued 表示「已经有一个泵任务排在队列里等着把它取走」。
    struct CoalesceSlot {
        std::function<void()> task;
        size_t bytes = 0;
        bool queued = false;
    };

    // 泵任务：轮到它执行时把槽位里的最新任务取出来跑。
    // 不用 lambda（项目约定），用仿函数。
    struct CoalescePump {
        EventWorkerPool* pool;
        uint32_t key;
        void operator()() const { pool->runCoalesced(key); }
    };

    EventWorkerPool() : m_stop(false), m_threadCount(0), m_liveWorkers(0) {
        unsigned hw = std::thread::hardware_concurrency();
        size_t n = hw ? (size_t)(hw / 2) : 2u;
        if (n < 2) n = 2;
        // 上限 8：Python 侧执行受 GIL 串行约束，线程再多也无法提升回调吞吐，
        // 反而增加切换开销。
        if (n > 8) n = 8;
        m_threadCount = n;
        // 先把存活计数置为 n，再起线程：否则 shutdown() 可能在线程尚未跑到
        // 「计数未减」的窗口里看到 0 就直接返回，留下仍在 wait 的线程。
        m_liveWorkers.store(n, std::memory_order_release);
        for (size_t i = 0; i < n; ++i) {
            std::thread([this] { run(); }).detach();
        }
    }

    // 不可拷贝
    EventWorkerPool(const EventWorkerPool&) = delete;
    EventWorkerPool& operator=(const EventWorkerPool&) = delete;

    // 正常路径下不会执行（单例刻意不析构）；保留为防御性实现，
    // 使任何按值持有的实例也能安全收尾。
    ~EventWorkerPool() { shutdown(); }

    // 前置条件：调用方**已持 m_mtx**。
    // ⚠ blockWhenFull == false 时**绝不等待**：调用方可能持有 GIL，等下去会把
    bool ensureSpaceLocked(std::unique_lock<std::mutex>& lock, bool blockWhenFull,
                           size_t costBytes) {
        if (m_stop.load()) return false;              // 进程收尾阶段丢弃新任务
        if (hasSpaceLocked(costBytes)) return true;
        if (!blockWhenFull) return false;

        // 队列已满：等待工作线程消费。wait_for 会在 notify 或超时后返回。
        // 计入等待者：run() 出队时据此决定是否真的 notify（无等待者时省掉一次内核调用）。
        m_spaceWaiters.fetch_add(1, std::memory_order_acq_rel);
        const bool drained = m_cvSpace.wait_for(
            lock, std::chrono::milliseconds(kSubmitTimeoutMs),
            [this, costBytes] { return m_stop.load() || hasSpaceLocked(costBytes); });
        m_spaceWaiters.fetch_sub(1, std::memory_order_acq_rel);
        if (m_stop.load()) return false;
        return drained;
    }

    // 前置条件：调用方**已持 m_mtx**。字节与条数两个上限取先撞上的那个。
    bool hasSpaceLocked(size_t costBytes) const {
        if (m_tasks.size() >= kMaxQueuedTasks) return false;
        return m_queuedBytes + m_slotBytes + costBytes <= kMaxQueuedBytes;
    }

    // 队列满丢弃日志的限流许可：每自然秒最多放行一条。
    // 返回 true 表示本次调用抢到了本秒的打印权（抢不到则只累计丢弃计数）。
    bool claimDropLogSlot() {
        const int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const int64_t prev = m_lastDropLogSec.exchange(nowSec, std::memory_order_relaxed);
        return prev != nowSec;
    }

    // 执行某个合并槽位里当前的最新任务。泵任务在工作线程上调用本函数。
    void runCoalesced(uint32_t key) {
        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            auto it = m_slots.find(key);
            if (it == m_slots.end()) return;
            CoalesceSlot& slot = it->second;
            slot.queued = false;
            m_slotBytes -= slot.bytes;
            slot.bytes = 0;
            task = std::move(slot.task);
            slot.task = nullptr;
            // 槽位刻意**保留**（task 为空、queued 为 false）：可合并的包 ID 只有十来个，
            // 常驻这些小节点比每次高频状态包都 erase/insert 便宜。
            // 取出一个就唤醒可能在等空间的提交方（无等待者时跳过，省掉空通知）。
            if (m_spaceWaiters.load(std::memory_order_acquire) > 0) {
                m_cvSpace.notify_one();
            }
        }
        if (!task) return;
        // 与 run() 同口径：兜住逃逸异常，避免单个任务终止整个工作线程。
        try {
            task();
        }
        catch (...) {
            if (!m_stop.load()) {
                Logger::getInstance().log(LOG_ERROR,
                    "[Engine] coalesced event task threw an exception");
            }
        }
    }

    void run() {
        // 原为 `#ifdef _WIN32 SetThreadPriority(..., ABOVE_NORMAL)`，现走 platform:: 抽象。
        platform::RaiseCurrentThreadPriority();
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(m_mtx);
                // 登记「空闲」：提交方据此判断是否需要真的唤醒（见 submit 的说明）。
                // 计数在持锁状态下增减，谓词也在同一把锁下检查，故不存在丢失唤醒窗口。
                m_idleWorkers.fetch_add(1, std::memory_order_acq_rel);
                m_cv.wait(lock, [this] { return m_stop.load() || !m_tasks.empty(); });
                m_idleWorkers.fetch_sub(1, std::memory_order_acq_rel);
                if (m_stop) {
                    break;
                }
                task = std::move(m_tasks.front().task);
                m_queuedBytes -= m_tasks.front().bytes;
                m_tasks.pop_front();
                // 取出一个就唤醒可能在等空间的提交方（无等待者时跳过，省掉空通知）。
                // 在持锁状态下 notify 是允许的（被唤醒者会立刻阻塞在锁上），
                // 这样保证"减一"与"通知"之间不会有观察窗口。
                if (m_spaceWaiters.load(std::memory_order_acquire) > 0) {
                    m_cvSpace.notify_one();
                }
                // 接力唤醒：队列里还有任务就再叫醒一个同伴。
                // 这是「批量提交只唤醒一次」得以成立的前提 —— 否则多出来的任务
                if (!m_tasks.empty() && m_idleWorkers.load(std::memory_order_relaxed) > 0) {
                    m_cv.notify_one();
                }
            }
            if (task) {
                // 任务内部自行 PyGILState_Ensure/Release。
                // 这里兜住任何逃逸异常，避免单个任务的异常终止整个工作线程。
                try {
                    task();
                }
                catch (...) {
                    // ⚠ 收尾阶段（m_stop 已置）不再记日志：此时静态对象可能已在
                    // 析构，getInstance() 后写入属析构后使用；异常本身在退出路径
                    // 也已无处置价值。
                    if (!m_stop) {
                        Logger::getInstance().log(LOG_ERROR, "[Engine] event task threw an exception");
                    }
                }
            }
        }
        // 唯一退出点：本线程栈上已无任务携带的 Python 对象，通知 shutdown()。
        // fetch_sub 后 notify（无锁 notify + 原子谓词）：shutdown() 的 wait_for
        // 会在被唤醒后重新检查谓词，不会错过「最后一个退出」的通知。
        m_liveWorkers.fetch_sub(1, std::memory_order_acq_rel);
        m_cvStop.notify_all();
    }

    std::deque<Entry> m_tasks;
    mutable std::mutex m_mtx;
    std::condition_variable m_cv;        // 工作线程等"有任务"
    std::condition_variable m_cvSpace;   // 提交方等"有空间"
    std::condition_variable m_cvStop;    // shutdown() 等"工作线程全退出"
    std::atomic<bool> m_stop;
    size_t m_threadCount;
    std::atomic<size_t> m_liveWorkers;   // 仍在 run() 内的工作线程数
    // 空闲（正阻塞在 m_cv 等任务）的工作线程数 / 正等待队列空间的提交方数。
    // 与 PacketBuffer 同口径：无等待者的 notify 只是纯内核调用开销，而这两处
    // notify 都在热路径上（每提交一次、每出队一次各一次），故按计数短路。
    std::atomic<int> m_idleWorkers{ 0 };
    std::atomic<int> m_spaceWaiters{ 0 };
    // 因队列满被丢弃的任务总数（不含收尾丢弃），供诊断与限流日志使用。
    std::atomic<uint64_t> m_droppedTasks{ 0 };
    // 因「只留最新值」被覆盖掉的旧任务总数（这些**不是**丢弃：新包已取代旧包）。
    std::atomic<uint64_t> m_coalescedTasks{ 0 };
    // 上一次「队列满」告警打印的秒数（steady_clock），用于限流（见 claimDropLogSlot）。
    std::atomic<int64_t> m_lastDropLogSec{ 0 };

    // 队列里所有条目占用的载荷字节 / 合并槽位里待执行任务占用的载荷字节。
    // 两者都由 m_mtx 保护（不做原子：它们只在持锁的入队/出队路径上读写）。
    size_t m_queuedBytes = 0;
    size_t m_slotBytes = 0;

    // 可合并包的槽位表（见 submitCoalesced）。
    std::unordered_map<uint32_t, CoalesceSlot> m_slots;

    // 已创建的实例指针（供 existingInstance()/atexit 用）。原子 + 常量初始化，
    // 自身没有析构动作，所以「退出时被访问」没有风险。
    inline static std::atomic<EventWorkerPool*> s_instance{nullptr};
};
