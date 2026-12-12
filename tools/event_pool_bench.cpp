// tools/event_pool_bench.cpp
// ============================================================
//  EventWorkerPool 提交路径对照基准（第 79 轮）
// ============================================================
// 被测对象 = 真身 application/Python/EventWorkerPool.h（不是复刻模型）。
//
// 对照的两条路径**都在真身里共存**，同一驱动双跑：
//   A（第 79 轮之前 ProtocolBatchDispatchTask 的实际行为）
//       —— 一个包有 N 个 Python 监听者时，逐次提交 N 个任务：
//          每次 submit 都要取一次 m_mtx + 做一次条件变量唤醒。
//   B（第 79 轮改造后的行为）
//       —— 同一批 N 个任务一次 submitBatch：
//          一次加锁推入全部、最多一次唤醒。
//
// 测的是什么
// ----------
// **纯提交开销**，不含任务执行：
//   每轮先 drain（提交栅栏任务并等它执行完 ⇒ 此前任务全部出队），
//   再静默 2ms 让 8 个工作线程全部回到 m_cv.wait —— 这一步不可省：
//   若工作线程没阻塞在条件变量上，notify_one 走的是「无等待者」快路径，
//   A 的 N 次唤醒与 B 的 1 次唤醒测不出差别，对照会退化成噪声。
//   随后只对「提交 N 个任务」这一段计时。
//
// 统计口径：每场景若干轮，报中位数 / 均值 / P90；中位数对调度抖动最稳。
// 正确性：每个任务自增一个计数，最终计数必须等于「轮数 × N」，否则退出码 1。
//
// 第 79 轮实测结论（供后续维护参考，勿凭直觉推翻）
// ------------------------------------------------
//   · 批量提交的**提交方成本与任务数几乎无关**（1 次加锁 + 1 次唤醒，其余任务
//     由工作线程在 run() 里接力唤醒）：N=1/2/4/8 → 4.9 / 4.6 / 5.0 / 5.9 μs。
//   · 逐次 submit 是线性的：3.7 / 6.1 / 11.6 / 20.2 μs（每次 submit 一次
//     futex 唤醒，实测约 3μs，是这条路径上最贵的单步）。
//   · ⇒ N≥2 批量胜（1.3x ~ 3.4x）；**N==1 批量反而亏 ~1.2μs**（装配 tasks
//     vector 的固定成本）⇒ 生产代码在调用方按监听者数量分流（见 PyEventHandler.h
//     的 ProtocolBatchDispatchTask）。
//   · 曾试过「批量入队 + 一次 notify_all」：**明显更差**（N=2 时 20.4μs vs
//     逐次 6.8μs）—— 任务数少于线程数时大量线程被唤醒后空转回去。
//
// 编译：tools/event_pool_bench.sh（手工拼 INCLUDE，与其它 *_test.sh 同口径）。
// 退出码：0 = 测量完成且计数校验通过；1 = 校验失败/环境异常。

#include "Python/EventWorkerPool.h"     // 真身被测对象
#include "Core/StartupParams.h"
#include "Core/Logger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
// Sleep 的毫秒精度依赖定时器分辨率；不抬到 1ms 时默认约 15.6ms，
// 每轮都要多睡一个量级 ⇒ 总耗时不可接受，故显式抬升并在结束时还原。
#pragma comment(lib, "winmm.lib")
#endif

// ------------------------------------------------------------
// 最小桩：LOG 宏需要的外部符号。
// Params::logger 默认 false ⇒ LOG 宏第一层短路，Logger 永远不会被真正调用；
// 这里只需保证符号存在且地址稳定（与 tools/_stream_frames_stubs.cpp 同路数）。
// ------------------------------------------------------------
bool Params::logger = false;

Logger& Logger::getInstance() {
    static alignas(Logger) unsigned char storage[sizeof(Logger)];
    return *reinterpret_cast<Logger*>(storage);
}

namespace {

std::atomic<uint64_t> g_executed{0};

// 一个 no-op 任务：只做一次原子自增，用于校验任务确实被执行过。
// 用无捕获 lambda ⇒ std::function 走 SBO，不引入堆分配，测量里只剩提交开销。
std::function<void()> makeNoopTask() {
    return [] { g_executed.fetch_add(1, std::memory_order_relaxed); };
}

// 等待池把已提交的任务全部**取出**。
// 栅栏任务与先前任务同队列 FIFO，它被执行即代表此前任务都已出队。
void drain(EventWorkerPool& pool) {
    std::atomic<bool> done{false};
    const bool accepted = pool.submit([&done] { done.store(true, std::memory_order_release); });
    if (!accepted) {
        std::fprintf(stderr, "FATAL: drain 的栅栏任务被池拒绝（队列满或收尾中）\n");
        std::exit(1);
    }
    while (!done.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}

// 等待执行计数达到 expect（带超时）。
// ⚠ drain() 只保证任务被**取出**，不保证**执行完** —— 任务在锁外运行，
//   多线程并行时「栅栏执行完」的那一刻，先前 pop 出来的任务可能仍在跑。
//   读取计数前必须走这一步，否则会把「读得太早」误判成「任务丢失」。
bool waitExecuted(uint64_t expect, int timeoutMs = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (g_executed.load(std::memory_order_relaxed) >= expect) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
}

struct Stats {
    uint64_t median = 0;
    uint64_t mean = 0;
    uint64_t p90 = 0;
    uint64_t minv = 0;
};

Stats summarise(std::vector<uint64_t>& samples) {
    Stats s;
    if (samples.empty()) return s;
    std::sort(samples.begin(), samples.end());
    s.minv = samples.front();
    s.median = samples[samples.size() / 2];
    s.p90 = samples[(samples.size() * 9) / 10];
    uint64_t sum = 0;
    for (uint64_t v : samples) sum += v;
    s.mean = sum / samples.size();
    return s;
}

// 场景 A：逐次 submit（第 79 轮之前的行为）
void runScenarioA(EventWorkerPool& pool, size_t n, int rounds, std::vector<uint64_t>& out) {
    out.reserve((size_t)rounds);
    for (int r = 0; r < rounds; ++r) {
        drain(pool);
#ifdef _WIN32
        ::Sleep(2);                     // 让工作线程全部回到 m_cv.wait
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
#endif
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t i = 0; i < n; ++i) {
            if (!pool.submit(makeNoopTask())) {
                std::fprintf(stderr, "FATAL: 场景 A 第 %d 轮第 %zu 次 submit 被拒\n", r, i);
                std::exit(1);
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        out.push_back((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
}

// 场景 B：一次 submitBatch（第 79 轮改造后的行为）
void runScenarioB(EventWorkerPool& pool, size_t n, int rounds, std::vector<uint64_t>& out) {
    out.reserve((size_t)rounds);
    for (int r = 0; r < rounds; ++r) {
        drain(pool);
#ifdef _WIN32
        ::Sleep(2);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
#endif
        const auto t0 = std::chrono::steady_clock::now();
        // 装配成本同样计入：真实路径里 ProtocolBatchDispatchTask 也要先构造
        // 这个 tasks vector（reserve + N 次 emplace_back），不能只算入队那一下。
        std::vector<std::function<void()>> batch;
        batch.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            batch.emplace_back(makeNoopTask());
        }
        const size_t accepted = pool.submitBatch(std::move(batch));
        if (accepted != n) {
            std::fprintf(stderr, "FATAL: 场景 B 第 %d 轮仅接受 %zu/%zu\n", r, accepted, n);
            std::exit(1);
        }
        const auto t1 = std::chrono::steady_clock::now();
        out.push_back((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
}

} // namespace

int main() {
#ifdef _WIN32
    ::timeBeginPeriod(1);               // 抬升定时器分辨率，让 Sleep(2) 真的只睡 2ms
#endif

    EventWorkerPool& pool = EventWorkerPool::instance();
    const size_t threads = pool.threadCount();

    // 轮数与批量规模：轮数取 300（每轮 2ms 静默 ⇒ 单场景约 0.6s），
    // 批量规模覆盖「包上 2 / 4 / 8 个监听者」这三个真实区间。
    const int rounds = 300;
    const std::vector<size_t> batches = { 1, 2, 4, 8 };

    std::printf("==== EventWorkerPool 提交路径对照（第 79 轮）====\n");
    std::printf("池线程数 = %zu   轮数 = %d   每轮静默 = 2ms\n", threads, rounds);
    std::printf("被测：真身 application/Python/EventWorkerPool.h\n\n");

    bool allOk = true;
    std::uint64_t expectTotal = 0;

    for (size_t n : batches) {
        g_executed.store(0, std::memory_order_relaxed);

        const uint64_t perSide = (uint64_t)rounds * (uint64_t)n;
        std::vector<uint64_t> sa, sb;
        runScenarioA(pool, n, rounds, sa);
        drain(pool);                     // 让 A 的任务全部出队再开始 B
        const bool aDone = waitExecuted(perSide);
        runScenarioB(pool, n, rounds, sb);
        drain(pool);                     // 等 B 的任务全部出队
        const bool bDone = waitExecuted(perSide * 2);

        const uint64_t expect = perSide * 2ull;   // A + B 各 rounds×n
        const uint64_t got = g_executed.load(std::memory_order_relaxed);
        const bool ok = (got == expect) && aDone && bDone;
        allOk = allOk && ok;
        expectTotal += expect;

        Stats a = summarise(sa);
        Stats b = summarise(sb);

        std::printf("---- N = %zu 个监听者 ----\n", n);
        std::printf("  A 逐次 submit  x%zu   中位数 %6llu ns   均值 %6llu ns   P90 %6llu ns\n",
                    n, (unsigned long long)a.median, (unsigned long long)a.mean,
                    (unsigned long long)a.p90);
        std::printf("  B submitBatch  x1    中位数 %6llu ns   均值 %6llu ns   P90 %6llu ns\n",
                    (unsigned long long)b.median, (unsigned long long)b.mean,
                    (unsigned long long)b.p90);
        if (b.median > 0 && a.median > b.median) {
            std::printf("  提交开销下降：%.2fx（每批省 %llu ns）\n",
                        (double)a.median / (double)b.median,
                        (unsigned long long)(a.median - b.median));
        }
        else if (a.median > 0) {
            std::printf("  提交开销变化：%.2fx（B 未更快，差 %lld ns）\n",
                        (double)a.median / (double)b.median,
                        (long long)b.median - (long long)a.median);
        }
        std::printf("  执行计数校验：got=%llu expect=%llu  A 跑完=%s  B 跑完=%s  %s\n\n",
                    (unsigned long long)got, (unsigned long long)expect,
                    aDone ? "是" : "否", bDone ? "是" : "否",
                    ok ? "[ OK ]" : "[BAD ]");
    }

    std::printf("==== 合计期望执行 %llu 次，退出码 = %d ====\n",
                (unsigned long long)expectTotal, allOk ? 0 : 1);

#ifdef _WIN32
    ::timeEndPeriod(1);
#endif
    return allOk ? 0 : 1;
}
