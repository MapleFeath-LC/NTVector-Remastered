#pragma once
//  TimeoutWatchService —— 全局共享的超时看门狗调度器
// 取代「每个超时看门狗一条 detached 线程」的旧模型。TanGame 的 4 个连接阶段
// ⚠ 与 EventWorkerPool 的语义分界（不可合并）：
// ⚠ 注册的 step 由 tick 线程执行，**不得阻塞**：原实现「等 deadline」的职责已由

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class TimeoutWatchService {
public:
    // step 返回 true 表示该看门狗已完成（判据满足 / 对象析构 / 流程中止 / 已超时），
    // 服务随后将其注销；返回 false 表示继续按 interval 轮询。
    using Step = std::function<bool()>;

    static TimeoutWatchService& instance() {
        // ⚠ 刻意**不析构**（裸 new，进程结束前不 delete）。
        // tick 线程是 detached 的：正常路径下 shutdown() 会把它们收干净，但只要
        // 有一个 step 卡住，栈对象析构（销毁 m_mtx / m_cv）就会与仍在 wait 里的
        // tick 线程赛跑 —— 典型的「析构后使用」。代价是退出时泄漏这一个对象，
        // 换掉一个只在退出瞬间才触发、现场极难复现的 UB。
        static TimeoutWatchService* svc = new TimeoutWatchService();
        s_instance.store(svc, std::memory_order_release);
        return *svc;
    }

    // 返回**已存在**的实例，尚未创建时返回 nullptr（不触发创建）。供 atexit 使用。
    static TimeoutWatchService* existingInstance() {
        return s_instance.load(std::memory_order_acquire);
    }

    // 注册一个周期看门狗：首个触发在 intervalMs 之后，之后每 intervalMs 一次。
    // 返回句柄，可用于 cancel()。intervalMs <= 0 会被夹到 kMinIntervalMs。
    uint64_t add(int intervalMs, Step step) {
        const int interval = intervalMs < kMinIntervalMs ? kMinIntervalMs : intervalMs;
        auto entry = std::make_shared<Entry>();
        entry->interval = std::chrono::milliseconds(interval);
        entry->next = std::chrono::steady_clock::now() + entry->interval;
        entry->step = std::move(step);

        uint64_t handle = 0;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            handle = ++m_nextHandle;
            m_entries.emplace(handle, std::move(entry));
        }
        // 可能把 tick 线程从「表为空时的长眠」或「睡向下一个 deadline」中叫醒，
        // 使其立刻按新表重算最近到期时刻。
        m_cv.notify_one();
        return handle;
    }

    // 主动注销。幂等；句柄无效时无操作。
    // ⚠ 只置标记不摘表：见文件头说明（避免与 tick 线程的 erase 竞争，也避免自锁）。
    void cancel(uint64_t handle) {
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            auto it = m_entries.find(handle);
            if (it == m_entries.end()) return;
            it->second->cancelled.store(true, std::memory_order_release);
        }
        m_cv.notify_one();
    }

    // 供诊断：当前仍有效的看门狗数（不含已置标记待摘除的）
    size_t activeCount() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        size_t n = 0;
        for (const auto& kv : m_entries) {
            if (!kv.second->cancelled.load(std::memory_order_acquire)) ++n;
        }
        return n;
    }

    // 进程收尾：置停止位并唤醒 tick 线程。幂等。
    // ⚠ 必须由 atexit 在解释器/静态对象析构**之前**调用。
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (m_stop) return;                 // 幂等：重复调用直接返回
            m_stop = true;
        }
        m_cv.notify_all();
    }

private:
    // 轮询间隔下限：更小的值不会让判据更快满足（判据由外部线程改变），
    // 只会让 tick 线程空转。20ms 是「肉眼无感的延迟」与「tick 开销」的折中。
    static constexpr int kMinIntervalMs = 20;

    struct Entry {
        std::chrono::milliseconds interval;
        std::chrono::steady_clock::time_point next;
        Step step;
        std::atomic<bool> cancelled{ false };
    };

    TimeoutWatchService() : m_stop(false), m_nextHandle(0) {
        std::thread([this] { run(); }).detach();
    }
    TimeoutWatchService(const TimeoutWatchService&) = delete;
    TimeoutWatchService& operator=(const TimeoutWatchService&) = delete;
    // 正常路径下不会执行（单例刻意不析构）；保留为防御性实现。
    ~TimeoutWatchService() { shutdown(); }

    void run() {
        for (;;) {
            std::vector<std::shared_ptr<Entry>> due;
            {
                std::unique_lock<std::mutex> lock(m_mtx);

                // 摘除已注销条目（cancel 只置标记，真正的 erase 在这里做）。
                for (auto it = m_entries.begin(); it != m_entries.end();) {
                    if (it->second->cancelled.load(std::memory_order_acquire)) {
                        it = m_entries.erase(it);
                    }
                    else {
                        ++it;
                    }
                }

                if (m_stop) break;

                if (m_entries.empty()) {
                    m_cv.wait(lock, [this] {
                        return m_stop || !m_entries.empty();
                        });
                    continue;
                }

                // 找最近到期时刻；未到则睡到那一刻（不忙等）。
                // 写法带括号是**故意的**：Windows SDK 的 <windows.h> 会定义
                // 函数式宏 `max(a,b)`，`...::max()` 会被宏当成 0 实参调用而报
                // C2589/C2059。加括号后 `max` 不会被当作宏调用点。
                auto nearest = (std::chrono::steady_clock::time_point::max)();
                for (const auto& kv : m_entries) {
                    if (kv.second->next < nearest) nearest = kv.second->next;
                }
                const auto now = std::chrono::steady_clock::now();
                if (nearest > now) {
                    m_cv.wait_until(lock, nearest);   // 被 add/cancel/shutdown 唤醒则重新重算
                    continue;
                }

                // 收集所有到期条目，并在锁内先把下次到期时刻乐观前移 ——
                // 保证「同一条目不会被连续两轮重复收集」。
                for (auto& kv : m_entries) {
                    Entry& e = *kv.second;
                    if (e.cancelled.load(std::memory_order_acquire)) continue;
                    if (e.next <= now) {
                        e.next = now + e.interval;
                        due.push_back(kv.second);
                    }
                }
            }   // 解锁后再执行 step：step 可能耗时或调用 add/cancel，持锁执行会阻塞注册方

            for (auto& e : due) {
                if (e->cancelled.load(std::memory_order_acquire)) continue;
                bool finished = false;
                try {
                    finished = e->step();
                }
                catch (...) {
                    // ⚠ 逃逸异常不得终止 tick 线程（否则**全部**看门狗一起失效，
                    // 比单个看门狗失效严重得多）。此处静默按「已完成」注销该条目；
                    // step 自身负责记录它关心的错误（原实现里看门狗本就无外层异常边界）。
                    finished = true;
                }
                if (finished) {
                    e->cancelled.store(true, std::memory_order_release);
                }
            }
        }
    }

    std::map<uint64_t, std::shared_ptr<Entry>> m_entries;
    mutable std::mutex   m_mtx;
    std::condition_variable m_cv;
    bool     m_stop;
    uint64_t m_nextHandle;

    // 已创建的实例指针（供 existingInstance()/atexit 用）。原子 + 常量初始化，
    // 自身没有析构动作，所以「退出时被访问」没有风险。
    inline static std::atomic<TimeoutWatchService*> s_instance{ nullptr };
};
