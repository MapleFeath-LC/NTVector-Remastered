#pragma once
#include <cstdint>
#include "Crypto/BitRotate.h"   // bits::zigzag_decode64
#include <atomic>
#include <vector>
#include <string>
#include <array>
#include <deque>
#include <map>
#include <mutex>
#include <tuple>
#include <condition_variable>
#include <algorithm>
#include <cstring>
#include <chrono>
#include "BlockRegistry.h"

// MCBE 1.21.120 SubChunk 数据抓取（基于 FNV-1a 块哈希，见 tools/gen_block_registry.py）。

class SubChunkClient {
public:
    struct BlockData {
        int x, y, z;
        std::string name;       // e.g. "minecraft:deepslate"
        std::string states_json; // e.g. {"pillar_axis":"y"}
        // 服务端 palette 里的**原始方块 hash**（1.21 起 block runtime id 就是它）。
        // name/states 为空表示本地注册表未收录该 hash —— 仍要保留，点方块时必须用它。
        uint32_t hash = 0;
    };

    // 子区块末尾携带的方块实体（告示牌/容器等），nbt_json 为其完整 NBT 的 JSON 串
    struct BlockEntity {
        int x, y, z;
        std::string nbt_json;
    };

    // 发送 SubChunkRequest 并等待响应,解析出所有非空气方块 + 方块实体(绝对世界坐标)
    static bool RequestBlocks(int ox, int oy, int oz,
                              const std::vector<std::array<int8_t, 3>>& offsets,
                              std::vector<BlockData>& out,
                              std::vector<BlockEntity>& entities,
                              int timeout_ms = 6000);

    // 兼容重载：只取方块，丢弃方块实体（既有调用点使用）
    static bool RequestBlocks(int ox, int oy, int oz,
                              const std::vector<std::array<int8_t, 3>>& offsets,
                              std::vector<BlockData>& out,
                              int timeout_ms = 6000);

    // 由数据包回调调用
    static void OnPacket(const std::vector<uint8_t>& payload);

    // 发送 NetworkChunkPublisherUpdate(121)：告知服务器视口中心，开启区块流式传输
    static void PublishChunks(int x, int y, int z, int radius);

    // 处理 LevelChunk(58)：解析 blob 哈希，发送 ClientCacheBlobStatus(135) 请求缺失 blob
    static void HandleLevelChunk(const std::vector<uint8_t>& data);

    // 处理 ClientCacheMissResponse(136)：按 blob 哈希入库服务端补发的子区块载荷。
    // 为什么必须要它：进服时块数据**不是**通过 SubChunk(174) 下发的，而是
    static void HandleClientCacheMissResponse(const std::vector<uint8_t>& data);

    // ---- 子区块缓存 ----
    // **不能**复用 s_mutex（那把锁会被 RequestBlocks 的 CV 长时间持有）。
    struct CachedBlock {
        int x, y, z;
        std::string name;
        std::string states;
        uint32_t hash = 0;
    };

    // 命中返回 true 并填 name/states；未命中不产生任何副作用（调用方随后走网络请求）。
    static bool TryGetCachedBlock(int x, int y, int z, std::string& name, std::string& states);

    // 同上，但同时给出服务端 palette 的原始 hash（空气 = 0）。点方块时应当用这个值：
    // 本地注册表可能缺少该版本的某些方块状态，用 name/states 反推会得到错误的 hash。
    static bool TryGetCachedBlockHash(int x, int y, int z, uint32_t& hash,
                                      std::string& name, std::string& states);

    // 只取 hash 的快速路径：**不构造** name/states（命中时每块省两次 string 拷贝/构造）。
    static bool TryGetCachedBlockHashOnly(int x, int y, int z, uint32_t& hash);

    // 批量版：一次调用 / 一次加锁 / 一次子区块分组，查多格。
    static void TryGetCachedBlockHashBatch(const int32_t* xs, const int32_t* ys,
                                           const int32_t* zs, size_t count,
                                           uint32_t* out, uint8_t* known);

    // 列出本地注册表里该方块名的**全部状态变体 hash**（如 minecraft:chest 有 4 个朝向）。
    static void CollectHashesByName(const std::string& name, std::vector<uint32_t>& out);

    // 反向查表：由方块 hash 取回 name/states。
    // 用途：物品堆栈里的 BlockRuntimeID 就是该方块的 hash，物品名只有数字 NetworkID 时，
    // 方块类物品可以靠它还原出 minecraft:xxx（无需解析 ItemRegistry）。
    static bool GetBlockNameByHash(uint32_t hash, std::string& name, std::string& states);

    // 写入/覆盖一个子区块的解析结果。blocks 为空（全空气）也会写入 —— 空结果同样值得缓存，
    // 否则对空气区域查询会反复打网络。
    static void CacheSubChunk(int ox, int oy, int oz,
                              const std::vector<BlockData>& blocks,
                              const std::vector<BlockEntity>& entities,
                              bool partial = false);

    // 单个方块变化（UpdateBlock 包）：把缓存里该坐标改成给定 hash 对应的方块。
    // 否则那块地永远被当成空气 —— 实测 .界面附魔 扫描不到刚放下的铁砧。
    static void SetCachedBlock(int x, int y, int z, uint32_t hash);

    // 命中子区块时返回其全部方块（供批量查询复用，省去逐块查找）。
    static bool TryGetCachedSubChunk(int ox, int oy, int oz, std::vector<CachedBlock>& out);

    // 断开/重连时清空（世界已变），并复位统计计数。
    static void ClearBlockCache();

    // 断线时中止一切「等网络回包」的阻塞：RequestBlocks / WaitCachedBlobs /
    // WaitCachedBlock 的谓词里都带世代比较，本函数 +1 世代并唤醒全部 CV，
    // 等待方立刻返回 false，不再各自白等到超时。
    // ⚠ 只碰原子变量与 notify（不取任何锁）⇒ 任何线程、任何时刻调用都不会死锁。
    static void AbortWaits();

    // 等某个坐标的方块缓存落地（条件变量，不靠固定 sleep）。
    static bool WaitCachedBlock(int x, int y, int z, uint32_t wantHash, int timeout_ms,
                                bool requireNonAir = false);

    // 缓存统计：hits / misses（仅用于日志与测试断言）。
    // bytes 为全部条目占用的估算总字节数（与 kMaxCachedBlockBytes 同一口径）。
    static void BlockCacheStats(uint64_t& hits, uint64_t& misses, size_t& entries,
                                size_t* bytes = nullptr);

    // 子区块坐标 = 世界坐标**向下取整**除以 16。
    static int FloorDiv16(int v) {
        const int q = v / 16;
        return (v < 0 && q * 16 != v) ? q - 1 : q;
    }

    // ---- 小端读取辅助 ----
    // 说明：Reader / zigzagv 必须是 public —— 本文件 cpp 内的静态自由函数
    // （ReadNbtValue / ReadNbtCompound）以 Reader 为参数，无法访问 private 成员。
    struct Reader {
        const uint8_t* p;
        size_t n;
        size_t off = 0;
        Reader(const std::vector<uint8_t>& d) : p(d.data()), n(d.size()) {}
        // 直接在一段外部字节上构造视图（零拷贝）：用于复用响应缓冲内部的子区块载荷，
        // 省去先复制成独立 vector 再解析的那次分配+拷贝。调用方须保证数据在 Reader 生命周期内有效。
        Reader(const uint8_t* d, size_t l) : p(d), n(l) {}
        // 先减后比：off + k 会整数回绕（畸形包里 plen 可达 2^64-1），回绕成小值
        // 就能绕过检查，随后 take()/skip() 得到越界指针。
        bool avail(size_t k) const { return off <= n && k <= n - off; }
        // 64 位长度专用：varint 长度前缀是 uint64，先转 size_t 再比较会在 32 位平台
        // 截断，从而放过超长声明（随后按原 uint64 循环就会越界读）。
        bool avail64(uint64_t k) const { return off <= n && k <= (uint64_t)(n - off); }
        uint8_t u8() { return p[off++]; }
        int8_t i8() { return (int8_t)p[off++]; }
        // 内置边界检查：u32le 是本 Reader 唯一无防护的原语（其余由外层 avail 保证）。
        uint32_t u32le() {
            if (off + 4 > n) { off = n; return 0; }
            const uint32_t v =  static_cast<uint32_t>(p[off])
                            | (static_cast<uint32_t>(p[off + 1]) << 8)
                            | (static_cast<uint32_t>(p[off + 2]) << 16)
                            | (static_cast<uint32_t>(p[off + 3]) << 24);
            off += 4; return v;
        }
        uint64_t varint() {
            uint64_t v = 0; int sh = 0;
            // EOF 防护：畸形/截断包可能让 varint 一直声称"后续还有字节"。
            // 不加边界时循环会一路 u8() 读到缓冲之外（堆越界读）；sh>=64 时再移位也是 UB。
            // 合法数据在遇到终止字节（高位为 0）时即退出，行为与原实现完全一致。
            while (off < n) {
                uint8_t b = u8();
                v |= (uint64_t)(b & 0x7F) << sh;
                if (!(b & 0x80)) break;
                sh += 7;
                if (sh >= 64) break;
            }
            return v;
        }
        // 带**截断检测**的 varint。合法 varint 必须以「高位为 0」的字节结尾；而上面的
        // varint() 在「数据耗尽」或「移位达 64 位」时也会正常返回（把截断包当成值 0 收下）。
        // 因此凡「0 也是合法值」的字段一律用本函数，否则畸形/截断包会被解析成假数据
        bool varint_checked(uint64_t& out) {
            if (!avail(1)) return false;
            const size_t before = off;
            out = varint();
            return off > before && !(p[off - 1] & 0x80);
        }
        void skip(size_t k) { off += k; }
        const uint8_t* take(size_t k) { const uint8_t* r = p + off; off += k; return r; }
    };

    // 收敛到 bits::zigzag_decode64（原本与另四处同义）。
    static int64_t zigzagv(uint64_t v) { return bits::zigzag_decode64(v); }

    // 反查注册表（二分）：hash -> 方块名 + 状态串。
    static bool Lookup(uint32_t hash, std::string& name, std::string& states);

    // 对外只读副本入口（neolib.load_blob_cache 用）。
    // blob 缓存本体是私有实现细节，插件只需要载荷字节，故只暴露这一个拷贝接口。
    static bool GetCachedBlobCopy(uint64_t hash, std::vector<uint8_t>& out);

private:

    // 完整缓存条目快照：条目存在且非 partial 时返回 true，并拷贝方块与方块实体。
    // RequestBlocks 用它把「重复扫描」降为零网络往返；partial 条目仍必须走网络补齐。
    static bool SnapshotCachedSubChunk(int ox, int oy, int oz,
                                       std::vector<BlockData>& blocks,
                                       std::vector<BlockEntity>& entities);

    // 追加式版本：把缓存条目直接并进 blocks/entities（不清空、不经中间容器）。
    // RequestBlocks 用它，省掉「缓存 → 临时 vector → 结果 vector」的第二次全量拷贝。
    static bool SnapshotCachedSubChunkInto(int ox, int oy, int oz,
                                           std::vector<BlockData>& blocks,
                                           std::vector<BlockEntity>& entities);

    // 解析子区块载荷 -> palette 哈希列表，并输出块存储结束偏移（方块实体从此开始）。
    enum StorageLayout { kStorageV8 = 0, kStorageV9 = 1, kStorageV9NoY = 2, kStorageV10 = 3 };
    static bool ParseSubchunk(const uint8_t* payload, size_t payload_size,
                              std::vector<uint32_t>& palette, size_t& storages_end,
                              int layout);

    static void AddBlock(std::vector<BlockData>& out, int x, int y, int z, uint32_t hash);
    static void AddBlocks(std::vector<BlockData>& out, int sx, int sy, int sz,
                          uint32_t single_hash, const std::vector<uint32_t>& palette);

    // 解析子区块载荷末尾的方块实体(网络 NBT 复合标签,直到载荷结束)。
    // 同样直接作用于外部字节（零拷贝）。
    static void ParseBlockEntities(const uint8_t* payload, size_t payload_size, size_t start_off,
                                   std::vector<BlockEntity>& entities);

    // 把一段子区块载荷（v9 + layer_count + y_index + 各层块存储）解码成**绝对坐标**方块，
    static bool DecodePayload(const uint8_t* payload, size_t payload_size,
                              int bx, int by, int bz,
                              std::vector<BlockData>& out,
                              std::vector<BlockEntity>& entities);

    // 解码一段子区块载荷（136 的 blob 或 174 条目里的 payload）：
    // 首字节 0x0A 有两种含义 ——「纯方块实体」NBT 根标签，或块存储协议版本号 10。
    // 先按实体 NBT 试，解不出方块再按块存储解析；haveStorage 输出是否解出了块存储。
    static bool DecodeAny(const uint8_t* data, size_t size, int cx, int cy, int cz,
                          std::vector<BlockData>& blocks,
                          std::vector<BlockEntity>& entities,
                          bool& haveStorage);

    // 取 136 入库的 blob 副本；未命中返回 false。
    static bool GetCachedBlob(uint64_t hash, std::vector<uint8_t>& out);
    // 只判断存在性，不复制载荷。补拉等待按 20ms 轮询时用它：
    // 原先每轮对每个缺失 blob 调一次 GetCachedBlob（整段拷贝，最大可达数十 KB），
    // 1.5s 的等待最多要白拷 75 轮，是进服扫描时无谓的内存带宽消耗。
    static bool HasCachedBlob(uint64_t hash);
    // 等这批 blob 全部入库（事件唤醒，不再 5ms 轮询）。
    static bool WaitCachedBlobs(const std::vector<uint64_t>& hashes, int timeout_ms);

    // ---- 子区块 blob 缓存（ClientCacheMissResponse 补发）----
    // hash -> 原始子区块载荷。容量有界（kMaxCachedBlobs），超出按插入顺序淘汰最旧。
    static std::mutex                                s_blobMutex;
    // 136 把 blob 入库后 notify_all；等待方持 s_blobMutex 复查谓词，
    // 不存在「先查后等」的丢失唤醒。
    static std::condition_variable                   s_blobCv;
    static std::map<uint64_t, std::vector<uint8_t>> s_blobCache;
    static std::deque<uint64_t>                      s_blobOrder;
    // 当前缓存里所有 blob 载荷的**总字节数**（与 s_blobCache/s_blobOrder 同步维护）。
    // 只限条数是不够的：单条载荷长度来自服务端 varint，并无上限，8192 条 × 数十 KB
    // 足以把常驻内存推到 GB 级；这里再加一道字节上限。
    static size_t                                    s_blobTotalBytes;
    // 个区块视距约 16×16×24 个子区块，两块世界即上千，取 8192 留足余量。
    static constexpr size_t                          kMaxCachedBlobs = 8192;
    // 载荷总字节上限（条数达标后仍可能超额，故两条约束同时生效）。
    static constexpr size_t                          kMaxCachedBlobBytes = 64u * 1024u * 1024u;

    // 全局请求状态
    static std::mutex s_mutex;
    static std::condition_variable s_cv;
    static bool s_pending;
    static std::vector<uint8_t> s_response;
    // 175 请求串行化：s_response/s_pending 是全局单例，两个线程同时调 RequestBlocks
    // 会互相取走对方的响应包（解析失败或解出错误方块）。这把锁把「发请求 → 等响应 →
    // 解析完」整段串起来；它永远在 s_mutex 之外先获取，收包线程只拿 s_mutex，无反向顺序。
    static std::mutex s_requestMutex;

    // 连接世代：AbortWaits() 自增。所有「等服务端回包」的阻塞都把进入时的值存下来，
    // 谓词里比较 —— 断线后条件永不再成立，靠这一位立刻出队而不是白等超时
    // （RequestBlocks 默认 6000ms × 3 次重试 = 断线最坏卡 18s）。
    static std::atomic<uint32_t> s_abortEpoch;

    // 子区块响应解析的熔断计数（连续失败次数 + 保护锁）。
    // 触发场景见 SubChunkClient.cpp 里 RequestBlocks 开头那段注释：解析不出来就
    // 不入缓存，下一次扫描又发一遍 175，短时间刷包会被服务端 bad_packet 踢下线。
    static std::mutex s_breakerMutex;
    static int        s_parseFails;
    static constexpr int kParseFailLimit = 8;

    // ---- 子区块缓存状态（与 s_mutex 分离，见头文件上方说明）----
    struct CacheEntry {
        std::vector<BlockData>   blocks;
        std::vector<BlockEntity> entities;
        // 部分缓存：只由 UpdateBlock(21) 单点写入、还没拿到整块子区块数据。
        // 这类条目里「查不到某坐标」**不能**当成空气（其余方块根本没下载），
        // 必须让调用方走网络重新请求；整块下发（CacheSubChunk）后置回 false。
        bool                     partial = false;
        // 本条目占用的估算字节数（两个 vector 的容量 + 每个元素里 string 的 capacity）。
        // 写入时算一次、命中时只读 —— 每次查询都重算是把代价压到最热的路径上。
        size_t                   bytes = 0;
        // 最近一次被读/写的逻辑时钟，淘汰时取最小者 ⇒ 近似 LRU。
        uint64_t                 lastUse = 0;
    };
    static std::mutex                                        s_cacheMutex;
    static std::condition_variable                           s_blockCv;   // 缓存写入唤醒（s_cacheMutex 配用）
    using BlockKey = std::tuple<int, int, int>;
    static std::map<BlockKey, CacheEntry>                    s_blockCache;
    // LRU 索引：lastUse -> 子区块键。s_cacheClock 单调且唯一，所以是一对一键。
    // 淘汰时取 begin() 就是「最久未使用」，O(log n)。
    // 原实现每次淘汰都线性扫全表找最小 lastUse：缓存打满（4096 条）之后，
    // 每写入一个子区块就白扫一遍 4096 条，大工程导入是 O(n²)。
    static std::map<uint64_t, BlockKey>                      s_lruIndex;
    static uint64_t                                          s_cacheHits;
    static uint64_t                                          s_cacheMisses;
    // 全部缓存条目占用的估算总字节数（与 s_blockCache 同步维护）。
    // 只限条数是不够的：单个子区块最多 4096 个方块，每块两份 std::string，
    // 4096 个子区块的理论上界是 GB 级（与 blob 侧 kMaxCachedBlobBytes 同因同解）。
    static size_t                                            s_blockCacheBytes;
    // 最近使用序的单调时钟（仅在持 s_cacheMutex 时自增）。
    static uint64_t                                          s_cacheClock;
    // 子区块上限（不是方块数）：4096 个子区块 ≈ 64 个视距区块的全部纵向层。
    static constexpr size_t                                  kMaxCachedSubChunks = 4096;
    // 条目总字节上限（与条数上限同时生效，任一超额即按 LRU 淘汰）。
    // 取值口径与 blob 侧 64MiB 同量级、再宽一档：这是解析后的高频查询目标，
    // 且块条目的固有膨胀比原始 blob 大（每个方块两份 string）。
    static constexpr size_t                                  kMaxCachedBlockBytes = 128u * 1024u * 1024u;
    // 单个子区块缓存条目上限（防守：畸形包可能解析出超过 4096 个方块）。
    static constexpr size_t                                  kMaxBlocksPerSubChunk = 4096;

    // ---- 缓存条目的占用估算与 LRU 淘汰（实现见 .cpp；调用方必须已持 s_cacheMutex）----
    // ⚠ 必须声明在 CacheEntry 之后：类内的参数类型要在**声明点**已可见，
    static size_t EntryBytesOf(const CacheEntry& e);
    static void   EvictLocked();
    static void   TouchLocked(CacheEntry& e, const BlockKey& key);
    // TryGetCachedBlockHash / TryGetCachedBlockHashOnly 的共用实现。
    // name/states 传 nullptr 表示调用方只要 hash（省掉两次 string 拷贝）。
    static bool   LookupCachedBlockHash(int x, int y, int z, uint32_t& hash,
                                        std::string* name, std::string* states);
};
