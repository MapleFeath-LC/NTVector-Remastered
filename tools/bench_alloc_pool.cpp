// 段缓冲池 / 载荷池的分配开销对照（只测「分配 + 复制 + 归还」这一段，不含网络）。
// A 旧写法：make_shared<vector<uint8_t>>(begin,end) —— 堆分配 + 控制块分配 + 复制。
// B 段池（裸对象）：池里取 vector，assign 复用容量 —— 只有复制。
// C 载荷池（string）：同上。
// D 段池（真实形态）：shared_ptr<vector> + weak_ptr 删除器把对象收回池 —— 复制 +
//   控制块分配（BufferChunk 就是这样拿的），这是 PacketBuffer 实际走的路径。
// 用法：bench_alloc_pool.exe [segmentBytes] [iters]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;

static double msSince(const Clock::time_point& t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

struct Pool {
    std::mutex m;
    std::vector<std::vector<uint8_t>*> freeChunks;
    size_t freeBytes = 0;
    static constexpr size_t kMaxFreeChunks = 16;
    static constexpr size_t kMaxFreeBytes = 64ULL * 1024 * 1024;
    ~Pool() {
        for (auto* p : freeChunks) delete p;
    }
};

int main(int argc, char** argv) {
    size_t kBytes = (argc > 1) ? (size_t)std::atoll(argv[1]) : 1024;
    int kIters = (argc > 2) ? std::atoi(argv[2]) : 200000;

    std::vector<uint8_t> src(kBytes, 0x5A);
    std::string payload(kBytes, 'x');
    size_t sink = 0;

    // A：旧写法（新分配 + 用完即释放）
    auto t = Clock::now();
    for (int i = 0; i < kIters; i++) {
        auto chunk = std::make_shared<std::vector<uint8_t>>(src.begin(), src.end());
        sink += chunk->size();
    }
    double msA = msSince(t);

    // B：段池（裸对象复用容量）
    std::vector<std::vector<uint8_t>*> freeList;
    t = Clock::now();
    for (int i = 0; i < kIters; i++) {
        std::vector<uint8_t>* obj;
        if (!freeList.empty()) {
            obj = freeList.back();
            freeList.pop_back();
        } else {
            obj = new std::vector<uint8_t>();
        }
        obj->assign(src.begin(), src.end());
        sink += obj->size();
        freeList.push_back(obj);
    }
    double msB = msSince(t);
    for (auto* p : freeList) delete p;

    // C：载荷池（string 复用）
    std::vector<std::string*> sfree;
    t = Clock::now();
    for (int i = 0; i < kIters; i++) {
        std::string* s;
        if (!sfree.empty()) {
            s = sfree.back();
            sfree.pop_back();
        } else {
            s = new std::string();
        }
        s->assign(payload);
        sink += s->size();
        sfree.push_back(s);
    }
    double msC = msSince(t);
    for (auto* p : sfree) delete p;

    // D：真实形态 —— shared_ptr + weak 删除器归池
    std::shared_ptr<Pool> pool = std::make_shared<Pool>();
    t = Clock::now();
    for (int i = 0; i < kIters; i++) {
        std::vector<uint8_t>* obj = nullptr;
        {
            std::lock_guard<std::mutex> g(pool->m);
            if (!pool->freeChunks.empty()) {
                obj = pool->freeChunks.back();
                pool->freeChunks.pop_back();
            }
        }
        if (!obj) obj = new std::vector<uint8_t>();
        obj->assign(src.begin(), src.end());
        sink += obj->size();
        std::weak_ptr<Pool> weak = pool;
        std::shared_ptr<std::vector<uint8_t>> chunk(obj, [weak](std::vector<uint8_t>* p) {
            if (auto sp = weak.lock()) {
                std::lock_guard<std::mutex> g(sp->m);
                sp->freeChunks.push_back(p);
                return;
            }
            delete p;
        });
        // chunk 在这里析构，等于「发完就丢」
    }
    double msD = msSince(t);

    printf("segment=%zu bytes  iters=%d  sink=%zu\n", kBytes, kIters, sink);
    printf("A make_shared<vector>        %.2f ms  (x1.00)\n", msA);
    printf("B pooled vector (raw)        %.2f ms  (x%.2f)\n", msB, msA / msB);
    printf("C pooled string              %.2f ms  (x%.2f)\n", msC, msA / msC);
    printf("D pooled vector (shared_ptr) %.2f ms  (x%.2f)\n", msD, msA / msD);
    return 0;
}
