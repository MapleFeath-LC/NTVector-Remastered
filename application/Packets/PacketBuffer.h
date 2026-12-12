#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <cstring>
#include <memory>
#include <atomic>
#include "BinaryWriter.h"

//  PacketBuffer —— 高吞吐发送缓冲（读写完全解耦）
//
// 写侧写入 active，满/超时后 move 进 ready 并换新段，写入方永不等待「发送完成」；
// 发送方一次 swap 走整个 ready（批量聚合），期间写入继续累积，读写彻底重叠。
// 每段按「varint 长度前缀 + 包体」排布，保持 Bedrock RakNet 帧格式。
// 公开方法内部加锁；take* 返回已脱离锁的独立存储，压缩/加密不阻塞写入方。

// 一段连续的待发送字节。用 shared_ptr 持有内存，因此在锁外、跨线程都安全。
using BufferChunk = std::shared_ptr<std::vector<uint8_t>>;

class PacketBuffer {
public:
    // 安全常量：单段缓冲区最大允许扩容到 256MB
    static constexpr size_t MAX_SAFE_BUFFER_SIZE = 256ULL * 1024 * 1024;

    // 活动段默认容量。达到后自动切换到新段（见 appendData 的 segmentLimit_ 逻辑）。
    static constexpr size_t DEFAULT_SEGMENT_SIZE = 1024ULL * 1024;

    // 就绪队列总字节上限（背压阈值）。超过后 appendData 才会等待发送方取走，
    // 避免极端情况下无界内存增长。
    static constexpr size_t DEFAULT_HIGH_WATERMARK = 32ULL * 1024 * 1024;

private:
    uint8_t* m_buffer;      // 活动段裸内存（POD，避免 vector<bool> 式陷阱与冗余初始化）
    size_t m_capacity;      // 活动段物理容量
    size_t m_writePos;      // 活动段已用字节

    // 已封段队列（等待发送）。deque 保证批量 swap 为 O(1)。
    std::deque<BufferChunk> m_ready;
    size_t m_readyBytes = 0;

    size_t m_segmentLimit = DEFAULT_SEGMENT_SIZE;
    size_t m_highWatermark = DEFAULT_HIGH_WATERMARK;

    // 累计统计（仅诊断用）
    size_t m_totalWritten = 0;
    size_t m_totalSegments = 0;
    size_t m_totalFlushed = 0;
    // 背压计数：等待次数 / 等待超时（写入被拒）次数。
    // 用于区分"卡顿来自发送端跟不上"还是"来自写入端过快"。
    size_t m_backpressureWaits = 0;
    size_t m_backpressureTimeouts = 0;
    // 写入被拒总次数（超上限 / 超时 / shutdown）。原实现拒绝后只返回 false，
    // 而 Python 侧的 settingscommand / command 均忽略返回值 ⇒ 插件看不到「指令被丢弃」，
    // 表现成建筑静默缺块。原子量：拒绝路径包含加锁前分支，且写入可能来自多个线程。
    std::atomic<size_t> m_droppedWrites{ 0 };

    // 段缓冲池。每封一段就要「新建 vector + 之后析构」，段可达数十 KB；
    // 发包速率高时就是持续的 malloc/free。这里把段对象缓存在池里，chunk 的删除器
    // 在最后一份引用消失时把对象收回池，下一封段直接复用容量（只剩一次 memcpy）。
    // 池由 shared_ptr 持有、删除器只持 weak_ptr：连接先于 chunk 销毁时池会自然回收，
    // 不会出现「删除器往已析构的池里塞对象」。
    struct ChunkPool {
        std::mutex m;
        std::vector<std::vector<uint8_t>*> freeChunks;
        size_t freeBytes = 0;
        static constexpr size_t kMaxFreeChunks = 16;
        static constexpr size_t kMaxFreeBytes = 64ULL * 1024 * 1024;
        ~ChunkPool() {
            for (auto* p : freeChunks) delete p;
        }
    };
    std::shared_ptr<ChunkPool> m_pool = std::make_shared<ChunkPool>();

    // 取一块可直接承载 n 字节的段（调用方须持 mtx 以访问 m_buffer）
    BufferChunk acquireChunkLocked(size_t n) {
        std::vector<uint8_t>* obj = nullptr;
        {
            std::lock_guard<std::mutex> g(m_pool->m);
            for (size_t i = m_pool->freeChunks.size(); i-- > 0;) {
                std::vector<uint8_t>* cand = m_pool->freeChunks[i];
                if (cand->capacity() >= n) {
                    obj = cand;
                    m_pool->freeBytes -= cand->capacity();
                    m_pool->freeChunks.erase(m_pool->freeChunks.begin() + (std::ptrdiff_t)i);
                    break;
                }
            }
        }
        if (!obj) obj = new std::vector<uint8_t>();
        // assign 复用已有容量；容量不够才会真正扩容
        obj->assign(m_buffer, m_buffer + n);

        std::weak_ptr<ChunkPool> weak = m_pool;
        return BufferChunk(obj, [weak](std::vector<uint8_t>* p) {
            if (std::shared_ptr<ChunkPool> pool = weak.lock()) {
                std::lock_guard<std::mutex> g(pool->m);
                if (pool->freeChunks.size() < ChunkPool::kMaxFreeChunks &&
                    pool->freeBytes + p->capacity() <= ChunkPool::kMaxFreeBytes) {
                    pool->freeBytes += p->capacity();
                    pool->freeChunks.push_back(p);
                    return;
                }
            }
            delete p;
        });
    }

    mutable std::mutex mtx;
    std::condition_variable cvData;      // 通知发送方：有数据可取
    std::condition_variable cvSpace;     // 通知写入方：高水位回落
    std::condition_variable cvEmpty;     // 通知等待方：缓冲已排空（quitGame flush 用）
    // cvEmpty 的等待者计数：发送热路径（takeAll）每批都会走到「可能排空」点，
    // 无等待者时 notify_all 纯属浪费系统调用，故仅在有等待者时才真正通知。
    std::atomic<int> m_emptyWaiters{ 0 };
    // cvData / cvSpace 的等待者计数。热路径事实：写侧每 append 一次就 notify 一次，而
    // 发送线程绝大多数时间在压缩/加密/发送（不在等），这些 notify 都是空唤醒；
    // 反之发送端每批 takeAll 后都 notify cvSpace，而写侧只在积压超高水位时才等。
    // 仅在确有等待者时通知，可把这两类空唤醒全部省掉。
    // 计数在**持 mtx 的状态**下增减，故与 notify 之间不存在丢失唤醒窗口：
    // 写侧持锁看到 0 时，发送线程要么还没进入等待（其 wait 谓词会立即看到新数据），
    // 要么等它再次取锁时数据已就绪、根本不进入等待。
    std::atomic<int> m_dataWaiters{ 0 };
    std::atomic<int> m_spaceWaiters{ 0 };
    bool shutdownFlag = false;

    // 未加锁的内部工具：把当前活动段封存进就绪队列（调用方须持锁）
    void sealActiveLocked() {
        if (m_writePos == 0) return;
        // 从池里取段（复用容量，不新建 vector），再整段复制一次数据。
        // 旧实现是每段 make_shared<vector>(begin,end)：分配 + 释放各一次，
        // 高频发包时全落在发送/写入线程的临界区里。
        BufferChunk chunk = acquireChunkLocked(m_writePos);
        m_readyBytes += m_writePos;
        m_totalFlushed += m_writePos;
        m_totalSegments++;
        m_writePos = 0;
        m_ready.emplace_back(std::move(chunk));
    }

    // 未加锁的内部工具：确保活动段有 required 字节可用（调用方须持锁）
    void ensureCapacityLocked(size_t required) {
        if (required <= m_capacity) return;

        // 目标容量不超过安全上限
        size_t target = required;
        if (target > MAX_SAFE_BUFFER_SIZE) target = MAX_SAFE_BUFFER_SIZE;

        size_t newCap = m_capacity ? m_capacity : DEFAULT_SEGMENT_SIZE;
        // 倍增到足以容纳 required，且必须在溢出前收敛到 target
        while (newCap < target) {
            if (newCap > target / 2) {   // 再翻倍就会越界，直接取 target
                newCap = target;
                break;
            }
            newCap *= 2;
        }
        if (newCap > MAX_SAFE_BUFFER_SIZE) newCap = MAX_SAFE_BUFFER_SIZE;

        uint8_t* newBuf = static_cast<uint8_t*>(::operator new(newCap));
        if (m_writePos > 0) {
            std::memcpy(newBuf, m_buffer, m_writePos);
        }
        if (m_buffer) {
            ::operator delete(m_buffer);
        }
        m_buffer = newBuf;
        m_capacity = newCap;
        if (m_segmentLimit > m_capacity) m_segmentLimit = m_capacity;
    }

    // 预留活动段容量（调用方须持锁）。与 ensureCapacityLocked 的区别：**不搬运已写入数据**，
    // 只在活动段为空时替换底层缓冲，用于 takeAll() 之后立即扩容的场景（数据刚被整段取走，
    // m_writePos 归零，搬运纯属浪费）。
    // 扩容走「分配新块 -> memcpy -> 释放旧块」，发生在持 mtx 的写入线程里，高频批量下发时
    // 会反复触发，表现为写入方偶发长停顿 + 发送方饿等。
    void reserveIdleLocked(size_t required) {
        if (required <= m_capacity) return;        // 已够用，不折腾
        if (m_writePos != 0) return;               // 有数据则不做（换缓冲会丢数据）
        if (required > MAX_SAFE_BUFFER_SIZE) required = MAX_SAFE_BUFFER_SIZE;

        uint8_t* newBuf = static_cast<uint8_t*>(::operator new(required));
        ::operator delete(m_buffer);               // m_writePos == 0，无需拷贝
        m_buffer = newBuf;
        m_capacity = required;
        if (m_segmentLimit > m_capacity) m_segmentLimit = m_capacity;
    }

    // 未加锁的内部工具：写入一个完整包（调用方须持锁，且已确认容量与背压）。
    // 返回 false = 「活动段已用字节 + 本包」超过 MAX_SAFE_BUFFER_SIZE，无法保证安全写入（拒绝）。
    bool writePacketLocked(const uint8_t* data, size_t dataSize) {
        // dataSize 已由调用方保证 <= MAX_SAFE_BUFFER_SIZE，转 int32 安全
        size_t varintLen = BinaryWriter::calculateVarintSizeFast((int32_t)dataSize);
        size_t required = m_writePos + varintLen + dataSize;

        // ⚠ ensureCapacityLocked 会把容量夹到 MAX_SAFE_BUFFER_SIZE。若 required 本身已超过该上限，
        //   夹紧后 m_capacity < required，继续写就会越界。此处在写入前显式拒绝。
        if (required > MAX_SAFE_BUFFER_SIZE) return false;

        if (required > m_capacity) {
            ensureCapacityLocked(required);
        }

        uint8_t* ptr = m_buffer + m_writePos;
        size_t written = BinaryWriter::uint_to_varint((uint64_t)dataSize, ptr);
        m_writePos += written;

        if (dataSize > 0) {
            std::memcpy(m_buffer + m_writePos, data, dataSize);
            m_writePos += dataSize;
        }
        m_totalWritten += written + dataSize;
        return true;
    }

    // appendData / appendDataWithTimeout 的共用实现。
    // 原先是两份约 40 行逐字重复的代码（上限检查、背压等待、shutdown 检查、写入、封段、
    // 条件唤醒），差异只有「超时值」与「超时是否计为失败」两点。重复的代价是：
    // 任何一处修正（例如背压判据、唤醒条件）都必须同步改两遍，漏改就出现两条语义不同的
    // 写路径。此处收敛成一份，两个公开函数只负责传入各自的超时语义。
    // countTimeout=true：背压等待超时且水位仍未回落 ⇒ 计 backpressureTimeouts 并判失败；
    // countTimeout=false：等待仅为兜底限流（appendData 的 50ms），不计超时、照常尝试写入。
    template<typename Rep, typename Period>
    bool appendImpl(const uint8_t* data, size_t dataSize,
        const std::chrono::duration<Rep, Period>& timeout, bool countTimeout) {
        size_t varintLen = BinaryWriter::calculateVarintSizeFast((int32_t)dataSize);
        size_t packetTotal = varintLen + dataSize;

        if (packetTotal > MAX_SAFE_BUFFER_SIZE) {
            m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        std::unique_lock<std::mutex> lock(mtx);

        // 背压：仅在内存高水位处等待，超时上限用于兜底避免死等
        if (m_readyBytes >= m_highWatermark && !shutdownFlag) {
            m_backpressureWaits++;
            m_spaceWaiters.fetch_add(1, std::memory_order_acq_rel);
            const bool ok = cvSpace.wait_for(lock, timeout, [&] {
                return shutdownFlag || m_readyBytes < m_highWatermark;
            });
            m_spaceWaiters.fetch_sub(1, std::memory_order_acq_rel);
            // 仅在真正发生背压且未能缓解时才判失败
            if (countTimeout && !ok && m_readyBytes >= m_highWatermark) {
                m_backpressureTimeouts++;
                m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        if (shutdownFlag) {
            m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        if (!writePacketLocked(data, dataSize)) {
            m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // 达到段阈值即封段，让发送方立即有机会取走（降低端到端延迟）
        if (m_writePos >= m_segmentLimit) {
            sealActiveLocked();
        }

        // 只在确有等待者时才唤醒发送方：发送线程忙（压缩/加密/发送）时省掉一次内核调用。
        // 持锁读取计数不会漏唤醒（见 m_dataWaiters 的说明）。
        if (m_dataWaiters.load(std::memory_order_acquire) > 0) {
            cvData.notify_one();
        }
        return true;
    }

public:
    explicit PacketBuffer(size_t initSize = DEFAULT_SEGMENT_SIZE) {
        if (initSize > MAX_SAFE_BUFFER_SIZE) initSize = MAX_SAFE_BUFFER_SIZE;
        if (initSize == 0) initSize = DEFAULT_SEGMENT_SIZE;

        m_segmentLimit = initSize;
        m_capacity = initSize;
        m_buffer = static_cast<uint8_t*>(::operator new(m_capacity));
        m_writePos = 0;
    }

    ~PacketBuffer() {
        {
            std::lock_guard<std::mutex> lock(mtx);
            shutdownFlag = true;
            m_ready.clear();
            m_readyBytes = 0;
        }
        cvData.notify_all();
        cvSpace.notify_all();
        if (m_buffer) {
            ::operator delete(m_buffer);
            m_buffer = nullptr;
        }
    }

    PacketBuffer(const PacketBuffer&) = delete;
    PacketBuffer& operator=(const PacketBuffer&) = delete;

    // ======== 配置 ========

    // 活动段封存阈值：单次 append 后达到该体积即封段投递，
    // 使发送方尽快拿到数据（降低小包延迟），同时限制单段内存占用。
    void setSegmentLimit(size_t bytes) {
        std::lock_guard<std::mutex> lock(mtx);
        // 段阈值不得越过安全上限：否则活动段可长到 MAX 以上，单次 append 的 required 就可能越界。
        if (bytes > MAX_SAFE_BUFFER_SIZE) bytes = MAX_SAFE_BUFFER_SIZE;
        m_segmentLimit = (bytes == 0) ? DEFAULT_SEGMENT_SIZE : bytes;
    }

    // ======== 写入 ========

    // 追加数据，自动添加 varint 长度头部。
    // 新语义：只有「已就绪队列达到内存高水位」时才会等待，
    //         等待发送方取走数据；不会因「某批正在发送中」而阻塞。
    bool appendData(const uint8_t* data, size_t dataSize) {
        // 50ms 只是「高水位处兜底限流」的等待上限，超时后仍照常尝试写入，
        // 因此不计 backpressureTimeouts（与原实现一致）。
        return appendImpl(data, dataSize, std::chrono::milliseconds(50), false);
    }

    bool appendData(const std::vector<uint8_t>& data) {
        return appendData(data.data(), data.size());
    }

    // 带超时的写入（保留原签名以兼容既有调用点）。
    // 新语义：超时只在「背压等待」时有意义；正常高频下发不会触发等待，
    //         因此不再出现「500ms 超时丢弃指令」的丢包。
    template<typename Rep, typename Period>
    bool appendDataWithTimeout(const uint8_t* data, size_t dataSize,
        const std::chrono::duration<Rep, Period>& timeout) {
        // 调用方给的超时是真判据：超时且水位未回落即判失败（计 backpressureTimeouts）。
        return appendImpl(data, dataSize, timeout, true);
    }

    // vector 重载：转发到指针版本，语义与超时完全一致。
    // 供 NetherNetConnectInstance::WritePacket 等使用，避免为「有超时」而多写一遍逻辑。
    template<typename Rep, typename Period>
    bool appendDataWithTimeout(const std::vector<uint8_t>& data,
        const std::chrono::duration<Rep, Period>& timeout) {
        return appendDataWithTimeout(data.data(), data.size(), timeout);
    }

    // 追加**已分帧**的字节：调用方已按「varint 长度前缀 + 包体」把 N 个包排好。
    // 用途 = 批量投递同类小包（engine.settingscommand_batch 一秒钟可达上千条），把
    // 「每包一次加锁 + 一次容量判断 + 一次 memcpy」合并为「整批一次」。
    // 语义与 appendDataWithTimeout 完全一致：同一高水位、同一封段阈值、同一唤醒策略；
    // 区别只有帧头由调用方写入、整段一次 memcpy、整批原子地成功或失败。
    // 返回 false = 体积越界 / shutdown / 背压等待超时 —— 此时一个字节都没写入。
    template<typename Rep, typename Period>
    bool appendFramed(const uint8_t* data, size_t size,
        const std::chrono::duration<Rep, Period>& timeout) {
        if (size == 0) return true;
        if (size > MAX_SAFE_BUFFER_SIZE) {
            m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        std::unique_lock<std::mutex> lock(mtx);

        // 背压：与 appendImpl 同一判据（整批作为一个写入单元，不再逐包等待）
        if (m_readyBytes >= m_highWatermark && !shutdownFlag) {
            m_backpressureWaits++;
            m_spaceWaiters.fetch_add(1, std::memory_order_acq_rel);
            const bool ok = cvSpace.wait_for(lock, timeout, [&] {
                return shutdownFlag || m_readyBytes < m_highWatermark;
            });
            m_spaceWaiters.fetch_sub(1, std::memory_order_acq_rel);
            if (!ok && m_readyBytes >= m_highWatermark) {
                m_backpressureTimeouts++;
                m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        if (shutdownFlag) {
            m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        const size_t required = m_writePos + size;
        // 与 writePacketLocked 相同的上限保护：ensureCapacityLocked 会把容量夹到
        // MAX_SAFE_BUFFER_SIZE，required 若已越界，夹紧后继续写就会越界。
        if (required > MAX_SAFE_BUFFER_SIZE) {
            m_droppedWrites.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (required > m_capacity) {
            ensureCapacityLocked(required);
        }
        std::memcpy(m_buffer + m_writePos, data, size);
        m_writePos += size;
        m_totalWritten += size;

        if (m_writePos >= m_segmentLimit) {
            sealActiveLocked();
        }
        if (m_dataWaiters.load(std::memory_order_acquire) > 0) {
            cvData.notify_one();
        }
        return true;
    }

    // ======== 读取 / 发送 ========

    // 等待有数据可发送。有数据立即返回 true；超时返回 false；shutdown 返回 false。
    template<typename Rep, typename Period>
    bool waitForData(const std::chrono::duration<Rep, Period>& timeout) {
        std::unique_lock<std::mutex> lock(mtx);
        // 登记为 cvData 的等待者（持锁增减）：写侧的 notify 依据该计数决定是否唤醒。
        m_dataWaiters.fetch_add(1, std::memory_order_acq_rel);
        cvData.wait_for(lock, timeout, [this] {
            return shutdownFlag || !m_ready.empty() || m_writePos > 0;
        });
        m_dataWaiters.fetch_sub(1, std::memory_order_acq_rel);
        return !shutdownFlag && (!m_ready.empty() || m_writePos > 0);
    }

    // 批量取出当前全部就绪数据，返回已脱离锁的独立存储：调用方可在锁外做压缩/加密/发送，
    // 期间写入方继续累积新数据。
    std::vector<BufferChunk> takeAll() {
        std::vector<BufferChunk> out;
        takeAll(out);
        return out;
    }

    /**
     * 复用调用方缓冲的 takeAll：发送线程每圈调用时可保住外层 vector 容量，
     * 稳态下不再每批一次堆分配。out 会被清空后填入本批全部段。
     */
    void takeAll(std::vector<BufferChunk>& out) {
        std::unique_lock<std::mutex> lock(mtx);

        // 把尚未封段的活动数据一并投递，避免残留在缓冲区里等待
        sealActiveLocked();

        out.clear();
        if (out.capacity() < m_ready.size()) out.reserve(m_ready.size());
        while (!m_ready.empty()) {
            out.emplace_back(std::move(m_ready.front()));
            m_ready.pop_front();
        }
        m_readyBytes = 0;

        // 此刻活动段已空（sealActiveLocked 刚把它投递出去），是扩容的最廉价时机：
        // 无需搬运任何数据。若此时活动段容量明显小于段阈值，就一次性补上，
        // 避免后续写入又走到 ensureCapacityLocked 的「分配+memcpy 全部数据」路径。
        if (m_capacity < m_segmentLimit) {
            reserveIdleLocked(m_segmentLimit);
        }

        // 仅在确有写入方在等空间时才通知：正常情况下（未积压到高水位）写侧不在等，
        // 每批一次的 notify_all 都是空唤醒。
        if (!out.empty() && m_spaceWaiters.load(std::memory_order_acquire) > 0) {
            cvSpace.notify_all();
        }
        // 取走后缓冲已排空（活动段 seal 进 out、就绪队列已清），唤醒 quitGame 的
        // flush 等待方。仅在有等待者时才真正 notify（热路径零开销）。
        if (m_emptyWaiters.load(std::memory_order_acquire) > 0) {
            cvEmpty.notify_all();
        }
    }

    // ======== 控制 ========

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(mtx);
            shutdownFlag = true;
        }
        cvData.notify_all();
        cvSpace.notify_all();
        cvEmpty.notify_all();
    }

    // ======== 查询 ========

    size_t currentSize() const {
        std::lock_guard<std::mutex> lock(mtx);
        return m_readyBytes + m_writePos;
    }

    // 活动段物理容量：供容量/扩容相关测试与诊断使用。
    size_t currentCapacity() const {
        std::lock_guard<std::mutex> lock(mtx);
        return m_capacity;
    }

    bool hasData() const {
        std::lock_guard<std::mutex> lock(mtx);
        return m_writePos > 0 || !m_ready.empty();
    }

    struct BufferStats {
        size_t size;            // 待发送总字节（就绪队列 + 活动段）
        size_t capacity;        // 活动段物理容量
        size_t queuedSegments;  // 就绪队列段数
        size_t totalWritten;    // 累计写入字节
        size_t totalFlushed;    // 累计被发送方取走的字节
        size_t totalSegments;   // 累计封段次数
        bool shutdown;
        // 背压指标：backpressureWaits = 进入高水位等待次数，backpressureTimeouts = 等待超时
        //（写入被拒）次数。两者非 0 说明发送端持续落后于写入端。
        size_t backpressureWaits;
        size_t backpressureTimeouts;
        // 写入被拒总次数：插件侧可据此区分「已投递」与「宿主丢弃」（SettingsCommand 无回执）。
        size_t droppedWrites;
    };

    BufferStats getStats() const {
        std::lock_guard<std::mutex> lock(mtx);
        BufferStats stats{};
        stats.size = m_readyBytes + m_writePos;
        stats.capacity = m_capacity;
        stats.queuedSegments = m_ready.size();
        stats.totalWritten = m_totalWritten + m_writePos;
        stats.totalFlushed = m_totalFlushed;
        stats.totalSegments = m_totalSegments;
        stats.shutdown = shutdownFlag;
        stats.backpressureWaits = m_backpressureWaits;
        stats.backpressureTimeouts = m_backpressureTimeouts;
        stats.droppedWrites = m_droppedWrites.load(std::memory_order_relaxed);
        return stats;
    }

    // ======== 维护 ========

    // 等待「缓冲已排空」（就绪队列与活动段均无数据），供优雅离服的 flush 段使用：
    // 调用方发出离服包后在此等待发送线程把整批取走，替代旧的 2ms 轮询。
    // 返回 true = 已排空；false = 超时或 shutdown。
    // 注意语义与 hasData()==false 一致：只保证「发送线程已取走」，不保证「网卡已发出」。
    template<typename Rep, typename Period>
    bool waitForEmpty(const std::chrono::duration<Rep, Period>& timeout) {
        std::unique_lock<std::mutex> lock(mtx);
        m_emptyWaiters.fetch_add(1, std::memory_order_acq_rel);
        const bool empty = cvEmpty.wait_for(lock, timeout, [this] {
            return shutdownFlag || (m_writePos == 0 && m_ready.empty());
        });
        m_emptyWaiters.fetch_sub(1, std::memory_order_acq_rel);
        return empty && !shutdownFlag;
    }
};
