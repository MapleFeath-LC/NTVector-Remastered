#include "SubChunkClient.h"
#include <unordered_map>
#include "Crypto/BitRotate.h"   // bits::load_le32
#include "Crypto/VarInt.h"      // varint/zigzag 的唯一实现
#include "NetworkNbtReader.h"   // 网络小端 NBT -> JSON（子区块/方块实体共用一份解析器）
#include "ClientInstance.h"
#include "Logger.h"
#include "StartupParams.h"
#include <json/json.h>
#include <chrono>
#include <cstdio>
#include <set>
#include <cstddef>
#include <thread>
#include <utility>

extern ClientInstance* g_client_instance;
extern unsigned int MinecraftBedrockProtocolVersion;   // 协议号（--protocol），dump 头部记录用

// blob 补拉的最长等待（毫秒）：RequestBlocks 发 135 后等 136 把载荷送达。
// 服务端通常在同一批次内回包，几毫秒到几十毫秒；1.5s 只是极端情况的上限。
static const int kBlobFetchWaitMs = 1500;

std::mutex SubChunkClient::s_mutex;
std::condition_variable SubChunkClient::s_cv;
bool SubChunkClient::s_pending = false;
std::vector<uint8_t> SubChunkClient::s_response;
std::mutex SubChunkClient::s_requestMutex;
std::atomic<uint32_t> SubChunkClient::s_abortEpoch{0};

void SubChunkClient::AbortWaits() {
    s_abortEpoch.fetch_add(1, std::memory_order_relaxed);
    // notify 不需要持锁：等待方被唤醒后自己重新拿锁复查谓词，谓词里已含世代比较。
    s_cv.notify_all();
    s_blobCv.notify_all();
    s_blockCv.notify_all();
}
std::mutex SubChunkClient::s_breakerMutex;
int        SubChunkClient::s_parseFails = 0;

std::mutex                                      SubChunkClient::s_cacheMutex;
std::condition_variable                         SubChunkClient::s_blockCv;
std::map<std::tuple<int, int, int>, SubChunkClient::CacheEntry> SubChunkClient::s_blockCache;
std::map<uint64_t, std::tuple<int, int, int>>                   SubChunkClient::s_lruIndex;
uint64_t                                        SubChunkClient::s_cacheHits = 0;
uint64_t                                        SubChunkClient::s_cacheMisses = 0;
size_t                                          SubChunkClient::s_blockCacheBytes = 0;
uint64_t                                        SubChunkClient::s_cacheClock = 0;

std::mutex                                      SubChunkClient::s_blobMutex;
std::condition_variable                         SubChunkClient::s_blobCv;
std::map<uint64_t, std::vector<uint8_t>>        SubChunkClient::s_blobCache;
std::deque<uint64_t>                            SubChunkClient::s_blobOrder;
size_t                                          SubChunkClient::s_blobTotalBytes = 0;

// ---- 工具 ----
// varint/zigzag 的语义与字节结果统一由 Crypto/VarInt.h 定义（本文件不再自己写循环）。
// 留这两个薄壳只为不改散落各处的调用点。
static void write_varint(std::vector<uint8_t>& out, uint64_t v) {
    varint::AppendVarUInt(out, v);
}
static void write_zigzag32(std::vector<uint8_t>& out, int32_t v) {
    varint::AppendZigZag32(out, v);
}
static void write_u32le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(v & 0xFF); out.push_back((v >> 8) & 0xFF);
    out.push_back((v >> 16) & 0xFF); out.push_back((v >> 24) & 0xFF);
}
// 定长标量一律显式按**小端**逐字节读，禁止 `memcpy(&v, p, n)` 依赖主机字节序。
static uint32_t read_u32le(const uint8_t* p) { return bits::load_le32(p); }
static uint64_t read_u64le(const uint8_t* p) {
    return (uint64_t)read_u32le(p) | ((uint64_t)read_u32le(p + 4) << 32);
}

bool SubChunkClient::Lookup(uint32_t hash, std::string& name, std::string& states) {
    size_t lo = 0, hi = kBlockRegistryCount;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (kBlockRegistry[mid].hash < hash) lo = mid + 1;
        else hi = mid;
    }
    if (lo < kBlockRegistryCount && kBlockRegistry[lo].hash == hash) {
        name = kBlockRegistry[lo].name;
        states = kBlockRegistry[lo].states;
        return true;
    }
    return false;
}

// 解析一层块存储（paletteType + 索引字 + palette），成功时把 palette 哈希追加到 palette。
// 失败时把读指针回滚到起始位置 —— v10 的层数是「读到解析失败为止」，回滚后剩下的字节
// 正好是紧跟在块存储后面的方块实体 NBT。
static bool ParseOneStorage(SubChunkClient::Reader& r, std::vector<uint32_t>& palette) {
    const size_t start = r.off;
    if (!r.avail(1)) return false;
    uint8_t pt = r.u8();
    int bits = pt >> 1;
    if (bits == 0) {
        // 单条目 palette: 读一个 zigzag varint(stateId),无索引
        if (!r.avail(1)) { r.off = start; return false; }
        // ⚠ 必须用 varint_checked：r.varint() 在 EOF 时**返回 0 且不推进游标**，
        uint64_t rid = 0;
        if (!r.varint_checked(rid)) { r.off = start; return false; }
        palette.push_back((uint32_t)(SubChunkClient::zigzagv(rid) & 0xFFFFFFFF));
        return true;
    }
    // 畸形包防护：索引位宽不能超过一个 32 位字的宽度。
    // bits>32 时 per_word = 32/bits = 0，随后 (4096+...)/per_word 触发整数除零崩溃；
    // bits==32 时 1u<<32 也是未定义移位。
    if (bits > 32) { r.off = start; return false; }
    int per_word = 32 / bits;
    size_t words = (4096 + per_word - 1) / per_word;
    if (!r.avail(words * 4)) { r.off = start; return false; }
    r.skip(words * 4);
    if (!r.avail(1)) { r.off = start; return false; }
    uint64_t psz = SubChunkClient::zigzagv(r.varint());   // paletteSize (zigzag)
    if (psz == 0 || psz > 100000) { r.off = start; return false; }
    for (uint64_t i = 0; i < psz; i++) {
        if (!r.avail(1)) { r.off = start; return false; }
        uint64_t rid = r.varint();
        palette.push_back((uint32_t)(SubChunkClient::zigzagv(rid) & 0xFFFFFFFF));
    }
    return true;
}

// 解析子区块载荷 -> palette 哈希列表。
// layout 见 SubChunkClient::StorageLayout：同一段字节按不同布局可能只有一种能解通。
bool SubChunkClient::ParseSubchunk(const uint8_t* payload, size_t payload_size,
                                   std::vector<uint32_t>& palette, size_t& storages_end,
                                   int layout) {
    if (!payload || payload_size == 0) return false;
    Reader r(payload, payload_size);
    if (!r.avail(1)) return false;
    uint8_t version = r.u8();
    // 块存储版本只可能是 8/9/10（网易 1.21.90 为 10）；超出范围说明这段字节不是块存储。
    if (version < 8 || version > 10) return false;

    if (layout == kStorageV10) {
        // 网易 v10：version 之后直接是块存储，**没有层数字节**（见 bot-apk/subchunk.go
        // 的 version>=10 分支）。存储一条接一条，直到解析失败或载荷结束；
        // 正常子区块最多两层（水/岩浆）。
        size_t layers = 0;
        while (layers < 2) {
            if (r.avail(1)) {
                // ⚠ 原来用 nb == 0x0A 判「后面是方块实体 NBT」，但层头的值是
                const size_t save = r.off;
                uint8_t nb = r.u8();
                r.off = save;
                if (nb == 0x0a) {
                    const int nbBits = (nb >> 1);
                    bool plausibleLayer = (nbBits >= 1 && nbBits <= 32);
                    if (plausibleLayer) {
                        const int per_word = 32 / nbBits;
                        const size_t words = (4096 + per_word - 1) / per_word;
                        // 层头(1) + 索引字(words*4) + palette 至少 1 字节
                        if (r.avail(1 + words * 4 + 1)) plausibleLayer = true;
                        else plausibleLayer = false;
                    }
                    if (!plausibleLayer) break;
                }
            }
            if (!ParseOneStorage(r, palette)) break;
            layers++;
        }
        storages_end = r.off;
        return layers > 0 && !palette.empty();
    }

    uint8_t layer_count = 1;
    if (layout == kStorageV9 || layout == kStorageV9NoY) {
        if (!r.avail(1)) return false;
        layer_count = r.u8();
        // 层数只可能是 1~2；过大说明这段字节不是块存储（防止把 NBT 当块存储解）。
        if (layer_count == 0 || layer_count > 2) return false;
        if (layout == kStorageV9) {
            if (!r.avail(1)) return false;
            r.i8(); // y_index
        }
    }
    for (uint8_t l = 0; l < layer_count; l++) {
        if (!ParseOneStorage(r, palette)) return false;
    }
    // 块存储结束偏移：方块实体紧接其后
    storages_end = r.off;
    return !palette.empty();
}

// ---- 网络 NBT 解析(方块实体)：解析器已提取到 NetworkNbtReader.h（与实体元数据共用）----

// 网易 1.21.90（本地注册表标的 819/g79）的 174 载荷有两种形态：
// 两种首字节同为 0x0A，必须先按块存储解（DecodeAny），解不出再走这里的实体扫描。
static const char* NeteaseActorBlockName(const std::string& actorId) {
    // 实体 id 有的是 "Chest"、有的带命名空间 "minecraft:chest"，统一去掉前缀再比。
    std::string id = actorId;
    const std::string kPrefix = "minecraft:";
    if (id.size() > kPrefix.size() && id.compare(0, kPrefix.size(), kPrefix) == 0) {
        id = id.substr(kPrefix.size());
    }
    if (id == "Chest") return "minecraft:chest";
    if (id == "TrappedChest") return "minecraft:trapped_chest";
    if (id == "Barrel") return "minecraft:barrel";
    if (id == "EnderChest") return "minecraft:ender_chest";
    if (id == "ShulkerBox") return "minecraft:shulker_box";
    if (id == "Hopper") return "minecraft:hopper";
    if (id == "Dispenser") return "minecraft:dispenser";
    if (id == "Dropper") return "minecraft:dropper";
    if (id == "Furnace") return "minecraft:furnace";
    if (id == "LitFurnace") return "minecraft:lit_furnace";
    if (id == "BlastFurnace") return "minecraft:blast_furnace";
    if (id == "LitBlastFurnace") return "minecraft:lit_blast_furnace";
    if (id == "Smoker") return "minecraft:smoker";
    if (id == "LitSmoker") return "minecraft:lit_smoker";
    if (id == "BrewingStand") return "minecraft:brewing_stand";
    return nullptr;
}

// ⚠ 一个 __tag 快照里可能含**不止一个** Block 复合标签（实测 chest 记录里同时出现了
static bool NeteaseFindBlockNbt(const std::string& blob, const std::string& actorId,
                                std::string& name, std::string& states_json) {
    const uint8_t* p = (const uint8_t*)blob.data();
    Json::FastWriter fw;
    std::vector<std::pair<std::string, std::string>> found;   // (name, states)
    // 每个 0x0A 候选起点都会跑一次**完整** NBT 解析（成功与失败都可能一路读到载荷
    // 末尾），逐个起点重试是 O(n²)：服务端给一段几 MB 的畸形快照即可长时间占满
    // 收包线程。这里加两道闸 —— 候选起点个数上限 + 累计读取字节预算。
    constexpr size_t kMaxProbeStarts = 256;
    constexpr size_t kMaxProbeReadBytes = 1u << 20;   // 1 MiB
    size_t probeStarts = 0;
    size_t readBudget = kMaxProbeReadBytes;
    // 依次以每个 0x0A 为候选起点尝试解析（快照前段是二进制字段，无法按定长跳过）。
    for (size_t i = 0; i + 2 < blob.size() && found.size() < 8; i++) {
        if (p[i] != 0x0a) continue;
        if (probeStarts >= kMaxProbeStarts || readBudget == 0) break;
        ++probeStarts;
        SubChunkClient::Reader rr(p + i, blob.size() - i);
        if (rr.u8() != 0x0a) continue;
        // 0 也是合法长度，所以必须用带截断检测的 varint：畸形 varint 会让
        // varint() 把「数据耗尽」当成值 0 正常返回，从而被当成合法复合标签。
        uint64_t nlen = 0;
        if (!rr.varint_checked(nlen)) continue;
        if (!rr.avail64(nlen)) continue;
        rr.skip((size_t)nlen);
        Json::Value obj;
        const bool parsed = NetworkNbt::ReadCompound(rr, obj);
        // 饱和扣减：实际读到的字节数即本次尝试的开销，超预算就归零。
        readBudget -= (rr.off < readBudget ? rr.off : readBudget);
        if (!parsed || !obj.isObject() || !obj.isMember("Block")) continue;
        const Json::Value& blk = obj["Block"];
        if (!blk.isObject() || !blk["name"].isString()) continue;
        std::string candName = blk["name"].asString();
        if (candName.empty()) continue;
        std::string candStates;
        if (blk.isMember("states") && blk["states"].isObject()) {
            candStates = fw.write(blk["states"]);
            if (!candStates.empty() && candStates.back() == '\n') candStates.pop_back();
        }
        // 同一段二进制会被多个 0x0A 起点重复解析出来，按 (name,states) 去重
        bool dup = false;
        for (size_t k = 0; k < found.size(); k++) {
            if (found[k].first == candName && found[k].second == candStates) { dup = true; break; }
        }
        if (!dup) found.push_back(std::make_pair(candName, candStates));
    }
    const char* expected = NeteaseActorBlockName(actorId);
    if (found.empty()) {
        // 空容器（箱子/漏斗等）的实体 NBT 可能**不含** Block 复合标签：快照里没有可用的
        if (!expected) return false;
        name = expected;
        states_json.clear();
        return true;
    }

    size_t pick = found.size();
    if (expected) {
        for (size_t k = 0; k < found.size(); k++) {
            if (found[k].first == expected) { pick = k; break; }
        }
    }
    if (pick == found.size()) {
        for (size_t k = 0; k < found.size(); k++) {
            if (!found[k].second.empty() && found[k].second != "{}") { pick = k; break; }
        }
    }
    if (pick == found.size()) pick = 0;

    if (expected) {
        // ⚠ 方块类型以「方块实体 id」为准，**绝不能**用 __tag 里扫到的 Block 标签：
        name = expected;
        states_json.clear();
        for (size_t k = 0; k < found.size(); k++) {
            if (found[k].first == name) { states_json = found[k].second; break; }
        }
    } else {
        name = found[pick].first;
        states_json = found[pick].second;
    }
    std::string candList;
    for (size_t k = 0; k < found.size() && k < 4; k++) {
        if (!candList.empty()) candList += ",";
        candList += found[k].first;
    }
    LOG(LOG_VERBOSE, "[SubChunk] actor id=", actorId, " candidates=", (int)found.size(),
        " [", candList, "] picked=", name, " states=", states_json);
    return !name.empty();
}

// 解析「纯方块实体」载荷：逐条读根复合标签，取出 x/y/z 与 Block{name,states}。
// 返回 true 表示至少识别出一条（调用方据此判定这是实体载荷而非块存储载荷）。
static bool ParseNeteaseEntityPayload(const uint8_t* payload, size_t payload_size,
                                      int bx, int by, int bz,
                                      std::vector<SubChunkClient::BlockData>& blocks) {
    SubChunkClient::Reader r(payload, payload_size);
    bool any = false;
    while (r.avail(1)) {
        if (r.u8() != 0x0a) break;                 // 只接受 root compound
        uint64_t nlen = r.varint();
        if (!r.avail64(nlen)) break;
        r.skip((size_t)nlen);                      // root 名称（通常为空）
        Json::Value obj;
        if (!NetworkNbt::ReadCompound(r, obj) || !obj.isObject()) break;
        any = true;
        int x, y, z;
        // 坐标来自服务端可控 NBT，非整型会让 asInt() 抛 Json::LogicError（无 C++ 异常边界）。
        try {
            x = obj.get("x", Json::Value(-99999)).asInt();
            y = obj.get("y", Json::Value(-99999)).asInt();
            z = obj.get("z", Json::Value(-99999)).asInt();
        }
        catch (const Json::Exception&) {
            continue;
        }
        if (x == -99999 || y == -99999 || z == -99999) continue;
        // 坐标必须落在本子区块内：二进制里偶然出现的 0x0A 也可能被当实体解析，
        // 那种垃圾记录会污染缓存、甚至让插件跑去点一个错误的位置。
        if (x < bx * 16 || x > bx * 16 + 15 ||
            y < by * 16 || y > by * 16 + 15 ||
            z < bz * 16 || z > bz * 16 + 15) {
            continue;
        }
        if (!obj.isMember("__tag") || !obj["__tag"].isString()) continue;
        std::string actorId;
        if (obj.isMember("id") && obj["id"].isString()) actorId = obj["id"].asString();
        std::string name, states;
        if (!NeteaseFindBlockNbt(obj["__tag"].asString(), actorId, name, states)) continue;
        // hash 留 0：本地注册表可能没有该版本的状态变体，由调用方用 name+states 反查。
        blocks.push_back({ x, y, z, name, states, 0 });
    }
    return any;
}

// 解析子区块载荷末尾的方块实体(网络 NBT 复合标签,直到载荷结束)。
// 直接作用于外部字节（零拷贝），start_off 为块存储结束偏移。
void SubChunkClient::ParseBlockEntities(const uint8_t* payload, size_t payload_size, size_t start_off,
                                        std::vector<BlockEntity>& entities) {
    if (!payload || payload_size == 0 || start_off > payload_size) return;
    Reader r(payload, payload_size);
    r.off = start_off;
    Json::FastWriter fw;
    while (r.avail(1)) {
        if (r.u8() != 0x0a) break;  // 期望 root compound
        uint64_t nlen = r.varint();
        if (!r.avail64(nlen)) break;
        r.skip((size_t)nlen);  // root name(通常为空)
        Json::Value obj;
        // ReadCompound 失败（截断/深度超限）时结果不可信，直接停止本批解析。
        if (!NetworkNbt::ReadCompound(r, obj) || !obj.isObject() || obj.empty()) break;
        BlockEntity e;
        // x/y/z 来自服务端可控的方块实体 NBT：double(如 1e18)/字符串/数组等
        try {
            e.x = obj.get("x", Json::Value(-99999)).asInt();
            e.y = obj.get("y", Json::Value(-99999)).asInt();
            e.z = obj.get("z", Json::Value(-99999)).asInt();
        }
        catch (const Json::Exception&) {
            continue;
        }
        e.nbt_json = fw.write(obj);
        if (!e.nbt_json.empty() && e.nbt_json.back() == '\n') e.nbt_json.pop_back();
        entities.push_back(std::move(e));
    }
}

// 把一段子区块载荷解码成绝对坐标方块（块存储部分）。见头文件声明。
bool SubChunkClient::DecodePayload(const uint8_t* payload, size_t payload_size,
                                   int bx, int by, int bz,
                                   std::vector<BlockData>& out,
                                   std::vector<BlockEntity>& entities) {
    if (!payload || payload_size == 0) return false;

    std::vector<uint32_t> palette;
    size_t storages_end = 0;
    // 同一段字节按不同布局各试一次：网易 1.21.90 的 174 载荷是 v10（version 后直接是
    // 块存储、没有层数字节），但别的场景可能仍是 v9。判定「解通」的标准：
    // palette 非空 + 块存储后面正好结束或紧跟 0x0A（方块实体 NBT）。
    const uint8_t version = payload[0];
    const int layoutsV10[3] = { kStorageV10, kStorageV9, kStorageV9NoY };
    const int layoutsV9[3]  = { kStorageV9, kStorageV9NoY, kStorageV10 };
    const int layoutsV8[3]  = { kStorageV8, kStorageV9NoY, kStorageV9 };
    const int* layoutCandidates = layoutsV8;
    if (version == 10) layoutCandidates = layoutsV10;
    else if (version == 9) layoutCandidates = layoutsV9;

    int usedLayout = -1;
    for (int ci = 0; ci < 3 && usedLayout < 0; ci++) {
        palette.clear();
        storages_end = 0;
        if (!ParseSubchunk(payload, payload_size, palette, storages_end, layoutCandidates[ci])) {
            continue;
        }
        if (palette.empty()) continue;
        // 块存储之后只可能是方块实体 NBT（或正好结束）。其它尾巴说明这段字节根本不是
        // 块存储（网易「纯方块实体」载荷首字节也是 0x0A，不设这道闸会把它当块存储解出垃圾）。
        if (storages_end < payload_size && payload[storages_end] != 0x0a) continue;
        usedLayout = layoutCandidates[ci];
    }
    if (usedLayout < 0) return false;

    // 预解析 palette：原实现 4096 次循环里每块都做一次二分查找 + 两个 string 构造
    struct ResolvedPaletteEntry {
        bool keep = false;       // 非空气
        std::string name;        // 本地注册表未收录时为空（hash 仍保留）
        std::string states;
    };
    std::vector<ResolvedPaletteEntry> resolved(palette.size());
    for (size_t pi = 0; pi < palette.size(); ++pi) {
        if (palette[pi] == 0) continue;                  // hash 0 = 空气
        std::string name, states;
        if (Lookup(palette[pi], name, states)) {
            if (name == "minecraft:air" || name == "minecraft:cave_air" ||
                name == "minecraft:void_air") {
                continue;
            }
            resolved[pi].name = std::move(name);
            resolved[pi].states = std::move(states);
        }
        // ⚠ 本地注册表未收录的 hash **也要保留**：点方块/openContainer 需要服务端的
        //   原始 hash；靠 name+states 反推在版本不一致（如网易 g79 与本地注册表的状态名
        //   不同）时会失败或被服务端判为 bad_packet。
        resolved[pi].keep = true;
    }

    // 块索引: paletteType 的 bits 需要从 payload 再解析一次（按刚刚解通的布局跳头部）
    Reader pr(payload, payload_size);
    if (!pr.avail(1)) return false;
    pr.u8();   // version
    if (usedLayout == kStorageV9 || usedLayout == kStorageV9NoY) {
        if (!pr.avail(1)) return false;
        pr.u8();   // layer_count
    }
    if (usedLayout == kStorageV9) { if (!pr.avail(1)) return false; pr.i8(); }
    if (!pr.avail(1)) return false;
    uint8_t pt = pr.u8();
    int bits = pt >> 1;

    if (bits == 0) {
        // 全部同一方块：直接用预解析结果批量填充
        if (resolved[0].keep) {
            const uint32_t hash0 = palette[0];
            out.reserve(out.size() + 4096);
            for (int lx = 0; lx < 16; lx++)
                for (int ly = 0; ly < 16; ly++)
                    for (int lz = 0; lz < 16; lz++)
                        out.push_back({ bx * 16 + lx, by * 16 + ly, bz * 16 + lz,
                                        resolved[0].name, resolved[0].states, hash0 });
        }
        ParseBlockEntities(payload, payload_size, storages_end, entities);
        return true;
    }

    // 与 ParseSubchunk 相同的畸形位宽防护：bits>32 会除零，bits==32 不能直接 1u<<32
    if (bits > 32) return false;
    int per_word = 32 / bits;
    size_t words = (4096 + per_word - 1) / per_word;
    if (!pr.avail(words * 4)) return false;
    uint32_t mask = (bits >= 32) ? 0xFFFFFFFFu : ((1u << bits) - 1);
    // 先按上限预留：一个满子区块最多 4096 块。缺了这一步，vector 每翻倍就
    // **逐元素拷贝一次**已有的 BlockData（每个带两个 std::string），
    // 4096 块的子区块累计要多拷 ~1.5 遍（≈6000 次字符串复制），全是白烧。
    if (out.capacity() - out.size() < 4096) out.reserve(out.size() + 4096);
    for (int linear = 0; linear < 4096; linear++) {
        size_t w = linear / per_word;
        int bitoff = (linear % per_word) * bits;
        const uint32_t word = read_u32le(pr.p + pr.off + w * 4);
        int pidx = (int)((word >> bitoff) & mask);
        if (pidx < 0 || pidx >= (int)resolved.size()) continue;
        if (!resolved[pidx].keep) continue;
        int lx = (linear >> 8) & 0xF;
        int lz = (linear >> 4) & 0xF;
        int ly = linear & 0xF;
        out.push_back({ bx * 16 + lx, by * 16 + ly, bz * 16 + lz,
                        resolved[pidx].name, resolved[pidx].states, palette[pidx] });
    }
    ParseBlockEntities(payload, payload_size, storages_end, entities);
    return true;
}

// 合并同一子区块的两个数据来源（blob 块存储 / 174 载荷里的方块实体）：
// 同坐标只保留一条，(name,states,hash) 以**块存储**为准（hash 非 0 优先），
// 实体推断出来的条目（hash=0、name 来自实体 id）只作为块存储缺失时的兜底。
// 形参按**值**接：三条调用点都是「合并完就丢弃来源」（`bb[k]`/`pb[k]`/`eb[i]` 之后
// 整个 vector 就释放），按值 + 调用处 std::move 可让两条 std::string 直接把堆缓冲
// 交出去，省掉一次「块名/状态串」的堆分配与拷贝（一个大子区块 4096 条）。
// 若按 const& 接，赋值路径只能逐字段拷贝，热点在世界加载期。
static void MergeBlock(std::vector<SubChunkClient::BlockData>& dst,
                       SubChunkClient::BlockData b) {
    // ⚠ 这里原来是**线性查重**：每个新条目都扫一遍 dst。
    static thread_local std::vector<int32_t> t_slot;   // 坐标 -> dst 下标（-1 = 空）
    static thread_local const void* t_owner = nullptr; // 缓存属于哪个 dst（防跨调用串用）
    // 缓存校验：同一个 dst 地址可能被不同调用复用（且可能已被 clear）。
    // 条件：地址不同 或 dst 变短（说明被重置过）就重建。
    static thread_local size_t t_count = 0;
    if (t_owner != (const void*)&dst || dst.size() != t_count) {
        t_owner = (const void*)&dst;
        t_slot.assign(4096, -1);
        for (size_t i = 0; i < dst.size(); i++) {
            const int idx = ((dst[i].x & 15) << 8) | ((dst[i].z & 15) << 4) | (dst[i].y & 15);
            t_slot[(size_t)idx] = (int32_t)i;
        }
    }
    t_count = dst.size();
    {
        const int idx = ((b.x & 15) << 8) | ((b.z & 15) << 4) | (b.y & 15);
        const int32_t hit = t_slot[(size_t)idx];
        if (hit >= 0 && (size_t)hit < dst.size()) {
            auto& cur = dst[(size_t)hit];
            if (cur.x == b.x && cur.y == b.y && cur.z == b.z) {
                if (cur.hash == 0 && b.hash != 0) {
                    cur = std::move(b);
                } else if (cur.hash != 0 && b.hash == 0 && cur.name.empty() && !b.name.empty()) {
                    cur.name = std::move(b.name);
                    cur.states_json = std::move(b.states_json);
                }
                return;
            }
        }
        t_slot[(size_t)idx] = (int32_t)dst.size();
        dst.push_back(std::move(b));
        t_count = dst.size();
        return;
    }
}

bool SubChunkClient::DecodeAny(const uint8_t* data, size_t size, int cx, int cy, int cz,
                               std::vector<BlockData>& blocks,
                               std::vector<BlockEntity>& entities,
                               bool& haveStorage) {
    blocks.clear();
    entities.clear();
    haveStorage = false;
    if (!data || size < 3) return false;

    // 0x0A 有两种含义：TAG_Compound（网易「纯方块实体」载荷）或块存储协议版本号 10。
    std::vector<BlockData>   storageBlocks;
    std::vector<BlockEntity> storageEntities;
    const bool gotStorage = DecodePayload(data, size, cx, cy, cz, storageBlocks, storageEntities);
    if (gotStorage) {
        haveStorage = true;
        blocks.swap(storageBlocks);
        entities.swap(storageEntities);
    }
    // 实体扫描同时用来补名字：块存储的 hash 本地注册表认不出时，用实体 id 反推方块名
    //（MergeBlock 只补 name/states，不动服务端给的 hash）。
    bool anyEntity = false;
    if (data[0] == 0x0a) {
        std::vector<BlockData> eb;
        anyEntity = ParseNeteaseEntityPayload(data, size, cx, cy, cz, eb);
        for (size_t i = 0; i < eb.size(); i++) MergeBlock(blocks, std::move(eb[i]));
    }
    return gotStorage || anyEntity;
}

bool SubChunkClient::GetCachedBlob(uint64_t hash, std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lk(s_blobMutex);
    auto it = s_blobCache.find(hash);
    if (it == s_blobCache.end()) return false;
    out = it->second;
    return true;
}

bool SubChunkClient::GetCachedBlobCopy(uint64_t hash, std::vector<uint8_t>& out) {
    return GetCachedBlob(hash, out);
}

bool SubChunkClient::HasCachedBlob(uint64_t hash) {
    std::lock_guard<std::mutex> lk(s_blobMutex);
    auto it = s_blobCache.find(hash);
    return it != s_blobCache.end() && !it->second.empty();
}

bool SubChunkClient::WaitCachedBlobs(const std::vector<uint64_t>& hashes, int timeout_ms)
{
    if (hashes.empty()) return true;
    std::unique_lock<std::mutex> lk(s_blobMutex);
    auto all = [&hashes] {
        for (size_t i = 0; i < hashes.size(); ++i) {
            auto it = s_blobCache.find(hashes[i]);
            if (it == s_blobCache.end() || it->second.empty()) return false;
        }
        return true;
    };
    if (all()) return true;
    if (timeout_ms <= 0) return false;
    const uint32_t epochAtEntry = s_abortEpoch.load(std::memory_order_relaxed);
    // wait_for 带谓词：虚假唤醒不会让调用方提前返回，超时返回 false 后仍复查一次。
    // 谓词里带上断线世代：ClearBlockCache 会清空 blob 表，清空后 all() 永不为真，
    // 不比较世代就只能白等到超时（进服扫描时最长 1.5s）。
    s_blobCv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        return all() || s_abortEpoch.load(std::memory_order_relaxed) != epochAtEntry;
    });
    return all();
}

// ClientCacheMissResponse(136)：varint 条数 × { u64 blob 哈希, varint 长度, 载荷 }。
// 载荷与 SubChunk(174) 条目的 payload 同构（v9 + 层块存储 + 方块实体），
// 只是**不带坐标** —— 坐标在之后引用该 blob 的 174 条目里。
void SubChunkClient::HandleClientCacheMissResponse(const std::vector<uint8_t>& data) {
    Reader r(data);
    if (!r.avail(1)) return;
    const uint64_t n = r.varint();
    if (n > 100000) return;

    size_t stored = 0;
    {
    std::lock_guard<std::mutex> lk(s_blobMutex);
    for (uint64_t i = 0; i < n; i++) {
        if (!r.avail(8)) break;
        const uint64_t h = read_u64le(r.p + r.off);
        r.skip(8);
        const uint64_t len = r.varint();
        if (!r.avail64(len)) break;
        const uint8_t* p = r.take((size_t)len);
        if (!p) break;
        // 单条就超过总预算的载荷直接丢弃：存进去只会立刻被淘汰逻辑踢掉，
        // 白付一次分配+拷贝；后续 174 条目取不到它即按「无缓存」走网络补拉。
        if (len > (uint64_t)kMaxCachedBlobBytes) {
            // 不计入 stored：这条没有真正入缓存，计入会让 "N/M stored" 统计虚高，
            // 掩盖真正的缓存失败（例如预算过小导致整批都被丢弃）。
            continue;
        }
        auto it = s_blobCache.find(h);
        if (it == s_blobCache.end()) {
            s_blobOrder.push_back(h);
            s_blobCache[h] = std::vector<uint8_t>(p, p + (size_t)len);
            s_blobTotalBytes += (size_t)len;
        } else {
            // 覆盖已有 key：s_blobOrder 里那条记录仍指向同一 hash，不重复入队；
            // 字节计数只调整差值（旧条目可能因重复补发而被替换）。
            s_blobTotalBytes -= it->second.size();
            it->second.assign(p, p + (size_t)len);
            s_blobTotalBytes += (size_t)len;
        }
        stored++;
        // 两种上限同时生效：条数或总字节任一超额都从最旧开始淘汰。
        while (s_blobOrder.size() > kMaxCachedBlobs || s_blobTotalBytes > kMaxCachedBlobBytes) {
            const uint64_t oldest = s_blobOrder.front();
            s_blobOrder.pop_front();
            auto old = s_blobCache.find(oldest);
            if (old != s_blobCache.end()) {
                s_blobTotalBytes -= old->second.size();
                s_blobCache.erase(old);
            }
        }
    }
    }
    // 锁外唤醒：等待方被唤醒后要重新拿 s_blobMutex 才能查谓词，
    // notify 放在锁内只会多一次争用。
    if (stored > 0) s_blobCv.notify_all();
    // 进服时每个区块都会触发一批 135/136，按 INFO 打会刷屏；这里只留调试级。
    LOG(LOG_VERBOSE, "[SubChunk] blob cache: ", (int)stored, "/", (int)n,
        " stored, total=", (int)s_blobCache.size(), " size=", (int)data.size());
}

void SubChunkClient::OnPacket(const std::vector<uint8_t>& payload) {
    std::lock_guard<std::mutex> lk(s_mutex);
    if (!s_pending) return;
    s_response = payload;
    s_pending = false;
    s_cv.notify_all();
}

//  子区块缓存
// 键粒度 = 子区块坐标。向下取整的实现见 SubChunkClient::FloorDiv16（头文件里，
// 便于对照实验直接测负数边界）。
static inline int floor_div16(int v) { return SubChunkClient::FloorDiv16(v); }

// ---- 缓存条目占用估算与 LRU 淘汰（调用方必须已持 s_cacheMutex）----
// 说明：这三个只能做成**成员**而不是文件内自由函数 —— s_blockCache / s_blockCacheBytes /
// CacheEntry 都在头文件的 private 段，自由函数没有访问权（编译期就会报 C2248）。
namespace {
// 口径：两个 vector 的容量 + 每个元素里 string 的实际堆占用。
size_t StringBytes(const std::string& s) {
    return s.capacity() > 15 ? s.capacity() + 1 : 0;
}
}  // namespace

size_t SubChunkClient::EntryBytesOf(const CacheEntry& e) {
    size_t total = sizeof(CacheEntry);
    total += e.blocks.capacity() * sizeof(BlockData);
    for (const auto& b : e.blocks) total += StringBytes(b.name) + StringBytes(b.states_json);
    total += e.entities.capacity() * sizeof(BlockEntity);
    for (const auto& be : e.entities) total += StringBytes(be.nbt_json);
    return total;
}

// 按「最久未使用」淘汰，直到同时满足条数上限与字节上限。
// ★ 走 s_lruIndex 的 begin()（最久未使用），O(log n)；不再全表扫描 ★
void SubChunkClient::EvictLocked() {
    while (s_blockCache.size() > kMaxCachedSubChunks ||
           s_blockCacheBytes > kMaxCachedBlockBytes) {
        if (s_lruIndex.empty()) {
            // 索引异常（理论上不可能）：兜底直接清空，绝不在热路径上退化成全表扫描。
            s_blockCache.clear();
            s_lruIndex.clear();
            s_blockCacheBytes = 0;
            return;
        }
        auto victim = s_lruIndex.begin();
        const BlockKey key = victim->second;
        s_lruIndex.erase(victim);
        auto it = s_blockCache.find(key);
        if (it == s_blockCache.end()) continue;      // 陈旧索引项：跳过
        s_blockCacheBytes -= it->second.bytes;
        s_blockCache.erase(it);
    }
}

// 命中/写入路径统一走这里：刷新 LRU 时间戳并同步索引。
// 故意不重算 bytes（够用且便宜）。lastUse 单调唯一 ⇒ 索引里换一条键即可。
void SubChunkClient::TouchLocked(CacheEntry& e, const BlockKey& key) {
    if (e.lastUse != 0) s_lruIndex.erase(e.lastUse);
    e.lastUse = ++s_cacheClock;
    s_lruIndex[e.lastUse] = key;
}

bool SubChunkClient::TryGetCachedSubChunk(int ox, int oy, int oz, std::vector<CachedBlock>& out) {
    const auto key = std::make_tuple(ox, oy, oz);
    std::lock_guard<std::mutex> lk(s_cacheMutex);
    auto it = s_blockCache.find(key);
    if (it == s_blockCache.end() || it->second.partial) { ++s_cacheMisses; return false; }
    TouchLocked(it->second, key);
    out.clear();
    out.reserve(it->second.blocks.size());
    for (const auto& b : it->second.blocks)
        out.push_back({ b.x, b.y, b.z, b.name, b.states_json });
    ++s_cacheHits;
    return true;
}

// 完整子区块缓存快照（含方块实体）。partial 条目不算命中 —— 里面的未命中坐标仍是
// 「未知」，必须让 RequestBlocks 走网络补齐。
bool SubChunkClient::SnapshotCachedSubChunk(int ox, int oy, int oz,
                                            std::vector<BlockData>& blocks,
                                            std::vector<BlockEntity>& entities) {
    blocks.clear();
    entities.clear();
    return SnapshotCachedSubChunkInto(ox, oy, oz, blocks, entities);
}

// 追加式快照：直接把缓存条目并进调用方的容器，**不经过中间 vector**。
// 原实现（RequestBlocks 里）是「先拷进 cb/ce，再从 cb/ce 拷进 out/entities」，
// 每个方块白拷两份（每份含两个 std::string ⇒ 每条目最多 8192 次分配）。
// 命中缓存的重复扫描（.开箱 / .实读 / 落槽）走的都是这条路。
bool SubChunkClient::SnapshotCachedSubChunkInto(int ox, int oy, int oz,
                                                std::vector<BlockData>& blocks,
                                                std::vector<BlockEntity>& entities) {
    const auto key = std::make_tuple(ox, oy, oz);
    std::lock_guard<std::mutex> lk(s_cacheMutex);
    auto it = s_blockCache.find(key);
    if (it == s_blockCache.end() || it->second.partial) return false;
    TouchLocked(it->second, key);
    const std::vector<BlockData>& src = it->second.blocks;
    const std::vector<BlockEntity>& srcE = it->second.entities;
    blocks.reserve(blocks.size() + src.size());
    blocks.insert(blocks.end(), src.begin(), src.end());
    entities.reserve(entities.size() + srcE.size());
    entities.insert(entities.end(), srcE.begin(), srcE.end());
    ++s_cacheHits;
    return true;
}

// 名字 -> 全部 hash 变体。
static const std::unordered_map<std::string, std::vector<uint32_t>>& block_hash_index() {
    static const std::unordered_map<std::string, std::vector<uint32_t>> idx = [] {
        std::unordered_map<std::string, std::vector<uint32_t>> m;
        m.reserve(kBlockRegistryCount * 2);
        for (size_t i = 0; i < kBlockRegistryCount; i++) {
            m[kBlockRegistry[i].name].push_back(kBlockRegistry[i].hash);
        }
        return m;
    }();
    return idx;
}

void SubChunkClient::CollectHashesByName(const std::string& name, std::vector<uint32_t>& out) {
    out.clear();
    if (name.empty()) return;
    const auto& idx = block_hash_index();
    auto it = idx.find(name);
    if (it == idx.end()) return;
    out = it->second;
}

bool SubChunkClient::GetBlockNameByHash(uint32_t hash, std::string& name, std::string& states) {
    name.clear();
    states.clear();
    if (hash == 0) return false;   // 0 = 空气
    return Lookup(hash, name, states);
}

bool SubChunkClient::TryGetCachedBlock(int x, int y, int z, std::string& name, std::string& states) {
    uint32_t hash = 0;
    return TryGetCachedBlockHash(x, y, z, hash, name, states);
}

bool SubChunkClient::TryGetCachedBlockHash(int x, int y, int z, uint32_t& hash,
                                           std::string& name, std::string& states) {
    return LookupCachedBlockHash(x, y, z, hash, &name, &states);
}

bool SubChunkClient::TryGetCachedBlockHashOnly(int x, int y, int z, uint32_t& hash) {
    // 只要 hash：不做 name/states 拷贝（每块两条 string，几十万次批量校验时是主要开销）。
    return LookupCachedBlockHash(x, y, z, hash, nullptr, nullptr);
}

bool SubChunkClient::WaitCachedBlock(int x, int y, int z, uint32_t wantHash, int timeout_ms,
                                     bool requireNonAir) {
    const auto key = std::make_tuple(floor_div16(x), floor_div16(y), floor_div16(z));
    std::unique_lock<std::mutex> lk(s_cacheMutex);
    auto ready = [&]() -> bool {
        auto it = s_blockCache.find(key);
        if (it == s_blockCache.end()) return false;
        for (const auto& b : it->second.blocks) {
            if (b.x == x && b.y == y && b.z == z) {
                if (wantHash != 0) return b.hash == wantHash;
                return requireNonAir ? (b.hash != 0) : true;
            }
        }
        return false;   // 未命中坐标 = 未知（partial 或空气），继续等
    };
    if (ready()) return true;
    const uint32_t epochAtEntry = s_abortEpoch.load(std::memory_order_relaxed);
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 400);
    while (s_blockCv.wait_until(lk, deadline) != std::cv_status::timeout) {
        if (ready()) return true;
        // 断线：缓存已被清空，ready() 永不为真 —— 立刻返回，不陪跑到 deadline。
        if (s_abortEpoch.load(std::memory_order_relaxed) != epochAtEntry) return false;
    }
    return ready();
}

bool SubChunkClient::LookupCachedBlockHash(int x, int y, int z, uint32_t& hash,
                                           std::string* name, std::string* states) {
    hash = 0;
    const auto key = std::make_tuple(floor_div16(x), floor_div16(y), floor_div16(z));
    std::lock_guard<std::mutex> lk(s_cacheMutex);
    auto it = s_blockCache.find(key);
    if (it == s_blockCache.end()) { ++s_cacheMisses; return false; }
    // 命中计数必须落在「真正返回 true」的点上：原实现在 find 成功后立即 ++hits，
    // 而 partial 缓存查不到坐标时又 ++misses ⇒ 同一次调用既记命中又记未命中，
    // hits+misses 之和大于调用次数，命中率统计被污染。
    for (const auto& b : it->second.blocks) {
        if (b.x == x && b.y == y && b.z == z) {
            hash = b.hash;
            if (name) *name = b.name;
            if (states) *states = b.states_json;
            TouchLocked(it->second, key);
            ++s_cacheHits;
            return true;
        }
    }
    // 部分缓存（只从 UpdateBlock 拿到过单格）里查不到该坐标 ⇒ **未知**，不是空气。
    // 返回 false 让调用方走一次网络请求，否则整片区域都会被当成空气。
    if (it->second.partial) { ++s_cacheMisses; return false; }
    // 整块已缓存但没有该坐标的条目 ⇒ 该处是**空气**。这是确定答案（空气方块不单独入表），
    // 再打一次网络也不会变出方块 —— 因此仍算命中，hash 保持 0、name/states 留空给调用方判空气。
    if (name) name->clear();
    if (states) states->clear();
    TouchLocked(it->second, key);
    ++s_cacheHits;
    return true;
}

void SubChunkClient::TryGetCachedBlockHashBatch(const int32_t* xs, const int32_t* ys,
                                               const int32_t* zs, size_t count,
                                               uint32_t* out, uint8_t* known) {
    if (!xs || !ys || !zs || !out || !known || count == 0) return;
    for (size_t i = 0; i < count; ++i) { out[i] = 0; known[i] = 0; }

    // 按子区块分组：坐标 -> 该子区块内的请求下标。
    // 用 vector 而不是 unordered_map：格子数上万时 unordered_map 的节点分配比排序贵，
    // 而排序还能让同一子区块的下标连续，之后遍历缓存条目时局部性也更好。
    struct Item { int32_t sx, sy, sz; uint32_t idx; };
    std::vector<Item> items;
    items.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        Item it;
        it.sx  = FloorDiv16(xs[i]);
        it.sy  = FloorDiv16(ys[i]);
        it.sz  = FloorDiv16(zs[i]);
        it.idx = (uint32_t)i;
        items.push_back(it);
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.sx != b.sx) return a.sx < b.sx;
        if (a.sy != b.sy) return a.sy < b.sy;
        if (a.sz != b.sz) return a.sz < b.sz;
        return a.idx < b.idx;
    });

    std::lock_guard<std::mutex> lk(s_cacheMutex);
    size_t i = 0;
    while (i < items.size()) {
        size_t j = i;
        while (j < items.size() && items[j].sx == items[i].sx
               && items[j].sy == items[i].sy && items[j].sz == items[i].sz) {
            ++j;
        }
        const auto key = std::make_tuple(items[i].sx, items[i].sy, items[i].sz);
        auto it = s_blockCache.find(key);
        if (it == s_blockCache.end()) {
            // 整个子区块没缓存：整组都未知。计数按组内格数累加，
            // 保持与单格版「一次调用一次计数」的统计口径可对齐。
            s_cacheMisses += (j - i);
            i = j;
            continue;
        }
        CacheEntry& e = it->second;
        if (e.partial) {
            // partial 条目里只可能命中少数坐标（由 UpdateBlock 写入），
            // 其余仍是未知，不能当空气 —— 落到下面的逐格查表，未命中继续标记未知。
        }
        // 为该子区块建一次坐标索引：blocks 的条目数上界 4096，格数上界也常是几千，
        // 直接对每个请求线性扫 blocks 是 O(组内格数 × 4096)，这里改成查表。
        // key 用子区块内的局部坐标 (0..15)³ 压成一个整数。
        // ★ 定长表代替 std::map ★：一个子区块最多 4096 个方块，用 map 就是 4096 次
        // 节点 malloc/free；批量校验几十万格时这完全是白烧的分配器压力。
        // thread_local 只建一次，之后每组 16KB memset 复位（≈微秒级）。
        static thread_local std::vector<int32_t> localIndex;
        if (localIndex.size() != 4096) localIndex.assign(4096, -1);
        else memset(localIndex.data(), 0xFF, 4096 * sizeof(int32_t));   // 0xFFFFFFFF = -1
        for (size_t k = 0; k < e.blocks.size(); ++k) {
            const int lx = e.blocks[k].x - items[i].sx * 16;
            const int ly = e.blocks[k].y - items[i].sy * 16;
            const int lz = e.blocks[k].z - items[i].sz * 16;
            if (lx < 0 || lx > 15 || ly < 0 || ly > 15 || lz < 0 || lz > 15) continue;
            localIndex[((uint32_t)lx << 8) | ((uint32_t)ly << 4) | (uint32_t)lz] = (int32_t)k;
        }
        for (size_t k = i; k < j; ++k) {
            const int lx = xs[items[k].idx] - items[k].sx * 16;
            const int ly = ys[items[k].idx] - items[k].sy * 16;
            const int lz = zs[items[k].idx] - items[k].sz * 16;
            const int32_t hit =
                localIndex[((uint32_t)lx << 8) | ((uint32_t)ly << 4) | (uint32_t)lz];
            if (hit >= 0) {
                out[items[k].idx] = e.blocks[(size_t)hit].hash;
                known[items[k].idx] = 1;
                ++s_cacheHits;
            } else if (!e.partial) {
                // 整块已缓存但没有该坐标 ⇒ 确定是空气（空气不单独入表）。
                out[items[k].idx] = 0;
                known[items[k].idx] = 1;
                ++s_cacheHits;
            } else {
                ++s_cacheMisses;   // partial 条目查不到 = 未知
            }
        }
        TouchLocked(e, key);
        i = j;
    }
}

void SubChunkClient::CacheSubChunk(int ox, int oy, int oz,
                                   const std::vector<BlockData>& blocks,
                                   const std::vector<BlockEntity>& entities,
                                   bool partial) {
    const auto key = std::make_tuple(ox, oy, oz);
    std::unique_lock<std::mutex> lk(s_cacheMutex);
    auto ins = s_blockCache.emplace(key, CacheEntry{});
    CacheEntry& e = ins.first->second;
    if (!ins.second) {
        // 已有完整块存储的条目不能被「只有方块实体」的新数据降级 —— 否则该子区块里
        // 其余坐标会从「已知」退回「未知」（甚至被当空气）。
        if (partial && !e.partial) return;
        // 覆盖已存在的子区块：先把它原本占的字节数从总量里扣掉（下面按新内容重算），
        // 再清空内容。漏扣会让总量只增不减，最终把整张表挤成一两格。
        s_blockCacheBytes -= e.bytes;
        e.blocks.clear();
        e.entities.clear();
    }
    const size_t n = std::min(blocks.size(), kMaxBlocksPerSubChunk);
    e.blocks.assign(blocks.begin(), blocks.begin() + (std::ptrdiff_t)n);
    e.entities = entities;
    // partial=true：只有方块实体、没有块存储 —— 未命中坐标仍然「未知」，查询时走网络。
    e.partial = partial;
    e.bytes = EntryBytesOf(e);
    s_blockCacheBytes += e.bytes;
    TouchLocked(e, key);
    EvictLocked();
    lk.unlock();
    s_blockCv.notify_all();
}

void SubChunkClient::SetCachedBlock(int x, int y, int z, uint32_t hash) {
    const auto key = std::make_tuple(floor_div16(x), floor_div16(y), floor_div16(z));
    std::unique_lock<std::mutex> lk(s_cacheMutex);
    auto ins = s_blockCache.emplace(key, CacheEntry{});
    CacheEntry& e = ins.first->second;
    const bool fresh = ins.second;
    if (fresh) {
        // 子区块还没整块下发过：为这一格建**部分**条目。
        // 旧实现在这里直接 return，导致「机器人进服之后才放下的箱子/铁砧」永远查不到：
        // 进服时该子区块若没进缓存（视距外/未请求过），UpdateBlock 就被丢弃，之后再查只会当空气。
        e.partial = true;
    }
    // 记账口径：先把该条目原有的估算值从总量里去掉，函数结尾按增量补回。
    // ⚠ 这里**不能**再对整个子区块调一次 EntryBytesOf：它是 O(方块数) 的，
    s_blockCacheBytes -= e.bytes;
    if (fresh) e.bytes = EntryBytesOf(e);   // 空条目：只算结构体与空 vector 的固定开销

    std::vector<BlockData>& blocks = e.blocks;

    // hash == 0（空气）/ 注册表判为 air：删掉该坐标条目即可 ——
    // TryGetCachedBlock 把「子区块已缓存但没有该坐标」当作空气。
    std::string name, states;
    bool isAir = (hash == 0);
    if (!isAir && Lookup(hash, name, states)) {
        if (name == "minecraft:air" || name == "minecraft:cave_air" ||
            name == "minecraft:void_air") {
            isAir = true;
        }
    }
    // 未缓存的子区块被「清成空气」：这条更新不含任何新信息（条目本来就没有该坐标，
    // 查询时同样是 partial ⇒ 走网络）。直接扔掉，避免大面积清场时凭空建出成百上千个空条目。
    if (fresh && isAir) {
        s_blockCache.erase(ins.first);
        return;
    }

    size_t delta = 0;
    bool changed = false;
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].x != x || blocks[i].y != y || blocks[i].z != z) continue;
        // 只增量修正这一条涉及的两段 string；capacity 与其它方块不受影响
        const size_t oldStr = StringBytes(blocks[i].name) + StringBytes(blocks[i].states_json);
        if (isAir) {
            delta -= oldStr;
            blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            blocks[i].hash = hash;
            blocks[i].name = name;
            blocks[i].states_json = states;
            delta += StringBytes(blocks[i].name) + StringBytes(blocks[i].states_json) - oldStr;
        }
        changed = true;
        break;
    }
    if (!changed && !isAir) {
        BlockData nb;
        nb.x = x;
        nb.y = y;
        nb.z = z;
        nb.name = name;
        nb.states_json = states;
        nb.hash = hash;
        const size_t capBefore = blocks.capacity();
        blocks.push_back(nb);
        // push_back 可能扩容，而记账用的是 capacity ⇒ 把这次容量增长一起算进来
        delta += (blocks.capacity() - capBefore) * sizeof(BlockData);
        delta += StringBytes(nb.name) + StringBytes(nb.states_json);
    }

    e.bytes += delta;
    s_blockCacheBytes += e.bytes;
    TouchLocked(e, key);
    EvictLocked();
    lk.unlock();
    s_blockCv.notify_all();
}

void SubChunkClient::ClearBlockCache() {
    // 换服/断线：先把所有「等子区块回包」的阻塞放出来，再清数据。
    // 顺序不能反：先清表的话，等待方被唤醒后会在空表上重新判定，
    // 只有靠世代位才能立刻退出。
    AbortWaits();
    {
        std::lock_guard<std::mutex> lk(s_cacheMutex);
        s_blockCache.clear();
        s_lruIndex.clear();
        s_cacheHits = 0;
        s_cacheMisses = 0;
        // 字节计数与 LRU 时钟必须一起归零：漏掉 bytes 会让换服后的新缓存一进来就被判超额、
        // 立刻把刚写入的条目淘汰掉（表现为「换服后查方块永远走网络」）。
        s_blockCacheBytes = 0;
        s_cacheClock = 0;
    }
    // blob 也是「世界数据」，换服/重连后哈希对不上，必须一起清。
    std::lock_guard<std::mutex> lkBlob(s_blobMutex);
    s_blobCache.clear();
    s_blobOrder.clear();
    s_blobTotalBytes = 0;
}

void SubChunkClient::BlockCacheStats(uint64_t& hits, uint64_t& misses, size_t& entries,
                                    size_t* bytes) {
    std::lock_guard<std::mutex> lk(s_cacheMutex);
    hits = s_cacheHits;
    misses = s_cacheMisses;
    entries = s_blockCache.size();
    if (bytes != nullptr) *bytes = s_blockCacheBytes;
}

// 发送 NetworkChunkPublisherUpdate(121)。
// ⚠ 本函数原来手搭包体，且把 saved_chunks 的计数写成 **lu32（四字节小端）**，
void SubChunkClient::PublishChunks(int x, int y, int z, int radius) {
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return;
    std::vector<uint8_t> pkt;
    write_varint(pkt, 121);
    write_zigzag32(pkt, x);
    write_varint(pkt, (uint64_t)(uint32_t)y);
    write_zigzag32(pkt, z);
    write_varint(pkt, (uint64_t)(uint32_t)radius);
    // saved_chunks 的计数是 **varuint**（gophertunnel 的 Uint32Length），不是四字节小端。
    // 原来写的 write_u32le(pkt, 0) 在空数组时多了三个字节，与
    // Packets/NetworkChunkPublisherUpdate.h 写的同一个包不一致，服务端只能按一种解析。
    write_varint(pkt, 0);
    conn->WritePacket(pkt);
}

// 处理 LevelChunk(58): 解析 blob 哈希,发送 ClientCacheBlobStatus(135) 请求缺失 blob
void SubChunkClient::HandleLevelChunk(const std::vector<uint8_t>& data) {
    // 诊断计数：进服时区块包成百上千条，只在前几条与每 50 条打一行，
    // 用来确认「LevelChunk 到底有没有带 blob 哈希、cache_enabled 是不是 1」。
    static uint64_t s_lcSeen = 0;
    static uint64_t s_lcHashes = 0;

    Reader r(data);
    if (!r.avail(4)) {
        LOG(LOG_WARN, "[LevelChunk] short packet size=", (int)data.size());
        return;
    }
    const int64_t lx = zigzagv(r.varint());   // x
    const int64_t lz = zigzagv(r.varint());   // z
    zigzagv(r.varint());                      // dimension
    uint64_t scc = r.varint();  // sub_chunk_count（协议 Varuint32，非 zigzag）
    // 常量对齐 FFM protocol/sub_chunk.go：
    // 0xFFFFFFFE = Limited 模式：后随 u16 HighestSubChunk，必须跳过 ——
    if (scc == 0xFFFFFFFEULL) {
        if (!r.avail(2)) { LOG(LOG_WARN, "[LevelChunk] truncated at limited header"); return; }
        r.skip(2);
    }
    if (!r.avail(1)) { LOG(LOG_WARN, "[LevelChunk] truncated before cache_enabled"); return; }
    uint8_t cache_enabled = r.u8();
    if (!cache_enabled) {
        const uint64_t seen = ++s_lcSeen;
        // 进服时每个区块都会来一条，只在前几条按 INFO 提示，其余降级避免刷屏。
        if (seen <= 3) {
            LOG(LOG_INFO, "[LevelChunk] x=", (long long)lx, " z=", (long long)lz,
                " subchunks=", (long long)scc, " cacheEnabled=0（服务端未开缓存，块数据随 174 直发）");
        } else {
            LOG(LOG_VERBOSE, "[LevelChunk] cacheEnabled=0 x=", (long long)lx, " z=", (long long)lz);
        }
        return;
    }
    if (!r.avail(1)) {       // 同上：先确认再有字节，避免把截断当成 n=0
        LOG(LOG_WARN, "[LevelChunk] truncated before blob count");
        return;
    }
    uint64_t n = r.varint();     // blob 哈希数量
    if (n > 100000) {
        LOG(LOG_WARN, "[LevelChunk] absurd blob count=", (long long)n, " size=", (int)data.size());
        return;
    }
    std::vector<uint64_t> hashes;
    // 上限按 4096 夹住：n 来自服务端 varint，太大时 reserve 一次就会打出一次大分配；
    // 真正能装下的条目远小于这个数（一个区块最多 24 层 × 每层若干 blob）。
    hashes.reserve((size_t)(n < 4096 ? n : 4096));
    for (uint64_t i = 0; i < n; i++) {
        if (!r.avail(8)) {
            LOG(LOG_WARN, "[LevelChunk] truncated in blob hashes at ", (long long)i, "/", (long long)n);
            break;
        }
        hashes.push_back(read_u64le(r.p + r.off)); r.skip(8);
    }
    const uint64_t seen = ++s_lcSeen;
    s_lcHashes += hashes.size();
    if (seen <= 3) {
        LOG(LOG_INFO, "[LevelChunk] x=", (long long)lx, " z=", (long long)lz,
            " subchunks=", (long long)scc, " blobs=", (int)hashes.size(),
            " totalBlobs=", (long long)s_lcHashes, " size=", (int)data.size());
    } else {
        LOG(LOG_VERBOSE, "[LevelChunk] x=", (long long)lx, " z=", (long long)lz,
            " subchunks=", (long long)scc, " blobs=", (int)hashes.size(),
            " totalBlobs=", (long long)s_lcHashes);
    }
    // 发送 ClientCacheBlobStatus(135): misses=全部哈希, haves=0
    if (hashes.empty()) return;
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (!conn) return;
    // 一次 resize + 直写：原来每个 hash 走 8 次 push_back（每次带容量判断），
    // 且 pkt 从空开始几何扩容。进服时 LevelChunk 成百上千条，这是可见的开销。
    const size_t head = 1 + 5 + 5;                       // id + misses count + haves count 的上限
    std::vector<uint8_t> pkt;
    pkt.resize(head + hashes.size() * 8);
    uint8_t* p = pkt.data();
    p += BinaryWriter::uint_to_varint(135u, p);
    p += BinaryWriter::uint_to_varint((uint64_t)hashes.size(), p);
    p += BinaryWriter::uint_to_varint(0u, p);
    for (uint64_t h : hashes) {
        // 小端序显式写八字节（与原 push_back 循环完全一致，不依赖主机字节序）
        for (int b = 0; b < 8; b++) *p++ = (uint8_t)(h >> (b * 8));
    }
    pkt.resize((size_t)(p - pkt.data()));                 // 裁掉预留的余量
    conn->WritePacket(pkt);
}

// 调试用：把响应开头若干字节转成十六进制（只在诊断日志里用）。
static std::string hex_head(const std::vector<uint8_t>& v, size_t n) {
    static const char* hx = "0123456789abcdef";
    std::string s;
    if (n > v.size()) n = v.size();
    for (size_t i = 0; i < n; i++) {
        if (i) s.push_back(' ');
        s.push_back(hx[v[i] >> 4]);
        s.push_back(hx[v[i] & 0xF]);
    }
    return s;
}

// ---- 原始字节落盘（网易改过 SubChunk 包，布局只能从真实字节反推） ----
// 每次进程启动重建 subchunk_dump.log，最多记 kDumpLimit 份收发原文，每份 8 KiB。
// 不做任何布局假设：解析失败时这些字节就是唯一可用的证据。
static const int kDumpLimit = 32;
static std::mutex g_dumpMutex;
static std::FILE* g_dumpFile = nullptr;
static bool      g_dumpOpened = false;
static int       g_dumpCount = 0;

static void SubChunkDumpRaw(const char* tag, const std::vector<uint8_t>& v, size_t len) {
    if (!Params::serverTrace) return;   // 默认不落盘：hex 拼接 + fflush 不该常驻
    std::lock_guard<std::mutex> lock(g_dumpMutex);
    if (g_dumpCount >= kDumpLimit) return;
    if (!g_dumpOpened) {
        g_dumpOpened = true;
        g_dumpFile = std::fopen("subchunk_dump.log", "w");
        if (!g_dumpFile) return;
        std::fprintf(g_dumpFile,
                     "# SubChunk raw wire dump (one run per file), protocol=%u\n",
                     MinecraftBedrockProtocolVersion);
    }
    if (!g_dumpFile) return;
    ++g_dumpCount;
    std::fprintf(g_dumpFile, "\n[%d] %s size=%zu\n", g_dumpCount, tag, v.size());
    static const char* hx = "0123456789abcdef";
    std::string s;
    const size_t n = (v.size() < len) ? v.size() : len;
    s.reserve(n * 3);
    for (size_t i = 0; i < n; i++) {
        if (i && i % 32 == 0) s.push_back('\n');
        else if (i) s.push_back(' ');
        s.push_back(hx[v[i] >> 4]);
        s.push_back(hx[v[i] & 0xF]);
    }
    if (n < v.size()) {
        char tailbuf[96];
        std::snprintf(tailbuf, sizeof(tailbuf), "\n... (%zu bytes truncated)", v.size() - n);
        s += tailbuf;
    }
    std::fputs(s.c_str(), g_dumpFile);
    std::fputc('\n', g_dumpFile);
    std::fflush(g_dumpFile);
    if (g_dumpCount == kDumpLimit) {
        std::fputs("# dump capped (restart to start a fresh file)\n", g_dumpFile);
        std::fflush(g_dumpFile);
    }
}

// ---- SubChunkEntry 尾部布局（各协议版本不同，运行时自选） ----
namespace {
enum EntryPayloadFmt { EP_LEN, EP_OPT };          // payload: varint 长度 / Optional 标志+长度
enum EntryHMFmt      { EHM_LEN, EHM_FIXED256, EHM_FIXED272, EHM_OPT };  // heightmap 数据格式
enum EntryBlobFmt    { EB_NONE, EB_U64, EB_OPT };  // blob hash: 无 / u64 / Optional u64
struct EntryLayout {
    EntryPayloadFmt payload;
    EntryHMFmt      hm;
    EntryBlobFmt    blob;
};

// 跳过一条 heightmap（类型字节已由调用方读掉）。返回 false 表示数据被截断。
static bool skip_heightmap(SubChunkClient::Reader& r, EntryHMFmt fmt, uint8_t typeByte) {
    bool has;
    if (fmt == EHM_OPT) {
        if (!r.avail(1)) return false;
        has = r.u8() != 0;            // Optional 有自己的存在标志
    } else {
        has = (typeByte == 1);        // 0 = 无数据，1 = 有数据
    }
    if (!has) return true;
    if (fmt == EHM_FIXED256) {         // 16×16 个高度，每列 1 字节，无长度前缀
        if (!r.avail(256)) return false;
        r.skip(256);
        return true;
    }
    if (fmt == EHM_FIXED272) {         // 16 行 × (varuint 16 + 16 个高度) = 272
        if (!r.avail(272)) return false;
        r.skip(272);
        return true;
    }
    const uint64_t n = r.varint();
    if (!r.avail64(n)) return false;
    r.skip((size_t)n);
    return true;
}

// 跳过一条 entry 的尾部：heightmap ×2 +（可选）blob hash。
// blobOut 非空时回填该条目的 blob 哈希（0 = 没有）：条目**没有 payload** 时，
// 服务端是在说「这个子区块你已经缓存过了」，块数据要从 136 入库的 blob 里取。
static bool skip_entry_tail(SubChunkClient::Reader& r, const EntryLayout& L,
                            uint64_t* blobOut = nullptr) {
    if (!r.avail(1)) return false;
    uint8_t hm = r.u8();
    if (!skip_heightmap(r, L.hm, hm)) return false;
    if (!r.avail(1)) return false;
    uint8_t rhm = r.u8();
    if (!skip_heightmap(r, L.hm, rhm)) return false;
    if (L.blob == EB_OPT) {
        if (!r.avail(1)) return false;
        if (r.u8()) {
            if (!r.avail(8)) return false;
            if (blobOut) *blobOut = read_u64le(r.p + r.off);
            r.skip(8);
        }
    } else if (L.blob == EB_U64) {
        if (!r.avail(8)) return false;
        if (blobOut) *blobOut = read_u64le(r.p + r.off);
        r.skip(8);
    }
    return true;
}

// SubChunkEntry 的 offset 是**子区块坐标**（相对请求 origin），合法区间是 0..15；
static const int kEntryOffsetLimit = 32;
static inline bool entry_offset_ok(int v) {
    return v >= -kEntryOffsetLimit && v <= kEntryOffsetLimit;
}

// 用某个候选布局试走一遍全部条目。校验：结果码合法、offset 在 ±32 内、**正好走到包尾**。
// 只有正确布局才可能同时满足这些条件（错位后几乎必然越界/剩余字节）。
static bool probe_entries(const uint8_t* p, size_t len, uint32_t count, const EntryLayout& L) {
    if (count > 4096) return false;
    SubChunkClient::Reader q(p, len);
    for (uint32_t i = 0; i < count; i++) {
        if (!q.avail(4)) return false;
        int8_t dx = q.i8(), dy = q.i8(), dz = q.i8();
        uint8_t res = q.u8();
        if (!entry_offset_ok(dx) || !entry_offset_ok(dy) || !entry_offset_ok(dz)) return false;
        if (res < 1 || res > 6) return false;
        // ⚠ 除 res=6(success_all_air) 外**所有**结果码都带 payload。
        if (res != 6) {
            if (L.payload == EP_OPT) {
                if (!q.avail(1)) return false;
                if (q.u8()) {
                    const uint64_t n = q.varint();
                    if (!q.avail64(n)) return false;
                    q.skip((size_t)n);
                }
            } else {
                const uint64_t n = q.varint();
                if (!q.avail64(n)) return false;
                q.skip((size_t)n);
            }
        }
        if (!skip_entry_tail(q, L)) return false;
    }
    return q.off == q.n;
}

// ---- 学习式尾部布局 ----
struct LearnedTails {
    bool ok = false;
    bool payloadOpt = false;                        // result==1 的 payload 是否带 Optional 标志
    int  len[7] = { -1, -1, -1, -1, -1, -1, -1 };   // 下标 = result(1..6)
};

// 回溯搜索的上限：正常响应几十个节点就收敛，留足余量只为挡住畸形包。
static const int kLearnNodeBudget = 4000000;

// 单条 entry 尾部（heightmap×2 + blob hash）的最大字节数。
static const int kMaxEntryTail = 600;

static bool entry_header_ok(const uint8_t* p, size_t n, size_t off) {
    if (off + 4 > n) return false;
    const int dx = (int)(int8_t)p[off];
    const int dy = (int)(int8_t)p[off + 1];
    const int dz = (int)(int8_t)p[off + 2];
    const uint8_t res = p[off + 3];
    return entry_offset_ok(dx) && entry_offset_ok(dy) && entry_offset_ok(dz) &&
           res >= 1 && res <= 6;
}

// 纯回溯（不记忆失败状态：失败与否取决于 len[] 当前取值，记忆化不成立）。
// 关键剪枝：候选尾长必须让下一个条目读出一个合法头；最后一条必须恰好落在包尾。
static bool learn_tails_dfs(const uint8_t* p, size_t n, size_t off, uint32_t i, uint32_t count,
                            int len[7], bool payloadOpt, int& budget) {
    if (i == count) return off == n;
    if (--budget <= 0) return false;
    if (!entry_header_ok(p, n, off)) return false;

    const uint8_t res = p[off + 3];
    size_t body = off + 4;
    if (res != 6) {   // 除 all_air 外都带 payload，长度自描述（同 probe_entries 的依据）
        SubChunkClient::Reader pr(p, n);
        pr.off = body;
        if (payloadOpt) {
            if (!pr.avail(1)) return false;
            if (pr.u8()) {
                uint64_t plen = 0;
                if (!pr.varint_checked(plen) || !pr.avail64(plen)) return false;
                pr.skip((size_t)plen);
            }
        } else {
            uint64_t plen = 0;
            if (!pr.varint_checked(plen) || !pr.avail64(plen)) return false;
            pr.skip((size_t)plen);
        }
        body = pr.off;
    }
    const int known = len[res];
    const bool last = (i + 1 == count);
    for (int t = 0; t <= kMaxEntryTail; t++) {
        if (known >= 0 && t != known) continue;      // 已定死就只试那一个
        const size_t nx = body + (size_t)t;
        if (nx > n) break;
        if (last) {
            if (nx != n) continue;
        } else if (!entry_header_ok(p, n, nx)) {
            continue;
        }
        const int save = len[res];
        len[res] = t;
        if (learn_tails_dfs(p, n, nx, i + 1, count, len, payloadOpt, budget)) return true;
        len[res] = save;
    }
    return false;
}
}  // namespace

bool SubChunkClient::RequestBlocks(int ox, int oy, int oz,
                                   const std::vector<std::array<int8_t, 3>>& offsets,
                                   std::vector<BlockData>& out,
                                   std::vector<BlockEntity>& entities,
                                   int timeout_ms) {
    std::shared_ptr<ConnectInstance> conn = g_connection_snapshot();
    if (offsets.empty() || !conn) return false;

    // 同一时刻只允许一个 175 请求在飞：s_response/s_pending 是全局单例，两个线程
    // 并发调用会把对方的响应包取走（串包 ⇒ 解析失败，或把别的子区块解成当前坐标的方块）。
    std::lock_guard<std::mutex> reqLock(s_requestMutex);

    // ---- 熔断（实机事故 vector-log-20261206-150222.txt） ----
    {
        std::lock_guard<std::mutex> blk(s_breakerMutex);
        if (s_parseFails >= kParseFailLimit) {
            LOG(LOG_WARN, "[SubChunk] 解析熔断中（连续失败 ", (int)s_parseFails,
                " 次），拒绝再发 SubChunkRequest，避免刷包被服务端踢下线");
            return false;
        }
    }

    // 先吃子区块缓存：完整条目直接复用，只有缺失/partial 的子区块才发网络请求。
    // 重复的 .开箱 / .界面附魔 扫描因此从「每次 27 个子区块往返」降为 0 次往返；
    // 进服后放置/破坏的方块由 UpdateBlock(21) 同步改写缓存，不会读到旧值。
    out.clear();
    entities.clear();
    std::vector<std::array<int8_t, 3>> missing;
    for (size_t i = 0; i < offsets.size(); i++) {
        const int cx = ox + offsets[i][0];
        const int cy = oy + offsets[i][1];
        const int cz = oz + offsets[i][2];
        // 命中缓存就直接并进 out/entities（一次拷贝），不再先落临时容器
        if (!SnapshotCachedSubChunkInto(cx, cy, cz, out, entities)) {
            missing.push_back(offsets[i]);
        }
    }
    if (missing.empty()) return true;   // 全部命中缓存：零网络往返

    // 只为缺失的子区块构建 SubChunkRequest(175)
    std::vector<uint8_t> req;
    write_varint(req, 175);
    write_zigzag32(req, 0);              // dimension 主世界
    write_zigzag32(req, ox);
    write_zigzag32(req, oy);
    write_zigzag32(req, oz);
    write_u32le(req, (uint32_t)missing.size());
    for (const auto& o : missing) {
        req.push_back((uint8_t)o[0]);
        req.push_back((uint8_t)o[1]);
        req.push_back((uint8_t)o[2]);
    }

    std::unique_lock<std::mutex> lk(s_mutex);
    bool ok = false;
    // 断线世代：进入时抓一份，谓词里比较 ⇒ 断线后立刻退出（不再 3×timeout 白等）
    const uint32_t epochAtEntry = s_abortEpoch.load(std::memory_order_relaxed);
    // 首个 SubChunkRequest 可能因服务器预热/批处理延迟数秒,超时后重试一次
    for (int attempt = 0; attempt < 3 && !ok; attempt++) {
        s_pending = true;
        s_response.clear();
        // 发送必须在锁外：OnPacket 由接收线程调用、也要拿 s_mutex，若 WritePacket
        // 因发送背压阻塞而我们仍持锁，接收线程就进不来 —— 等响应的我们和唯一能
        // 投递响应的接收线程互相锁死。wait_for 前会先查谓词，故不会丢唤醒。
        lk.unlock();
        // 175 不再做发送限速：服务端对本维度没有该限制，原来的 120ms 间隔让
        if (attempt == 0) SubChunkDumpRaw("tx SubChunkRequest(175)", req, 8192);
        conn->WritePacket(req);  // 发送
        lk.lock();
        ok = s_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                           [epochAtEntry] {
                               return !s_pending ||
                                   s_abortEpoch.load(std::memory_order_relaxed) != epochAtEntry;
                           });
        s_pending = false;
        if (!ok && s_abortEpoch.load(std::memory_order_relaxed) != epochAtEntry) {
            return false;   // 断线：不再重试（重试只会多等 2×timeout）
        }
    }
    if (!ok) return false;  // 多次超时

    const std::vector<uint8_t>& resp = s_response;
    Reader r(resp);
    // 最少 9 字节：u8(1) + 4×varint(各最少 1) + u32le(4)。原 avail(6) 少算了
    // u32le 的 4 字节 —— 越界读由本轮 u32le() 内置检查兜底，这里同步把外层
    // 校验改成真实最小值（对合法包恒真，不影响正常路径）。
    if (!r.avail(9)) return false;
    uint8_t cacheEnabled = r.u8();
    zigzagv(r.varint());       // dimension
    const int64_t rx = zigzagv(r.varint());
    const int64_t ry = zigzagv(r.varint());
    const int64_t rz = zigzagv(r.varint());
    uint32_t count = r.u32le();
    LOG(LOG_VERBOSE, "[SubChunk] resp size=", (int)resp.size(), " cache=", (int)cacheEnabled,
        " origin=", (int)rx, ",", (int)ry, ",", (int)rz, " count=", (int)count,
        " hex=", hex_head(resp, 48));
    // 服务端可能对**整列**作答：请求 1 个 offset 却回 256 条（16×16 整层，实测本服如此）。
    // 旧判据 count > missing*2+16 直接把这种合法响应判死，现在只做「荒谬值」兜底。
    if (count > 65536) return false;

    // 网易改过 SubChunk 响应布局：把原文落盘，解析失败时这就是唯一证据。
    SubChunkDumpRaw("rx SubChunk(174)", resp, 8192);

    // ⚠ SubChunkEntry 尾部布局在各协议版本间不同：heightmap 数据可能是 varint 长度前缀
    static const EntryLayout kLayouts[] = {
        // 实测本服务器（网易 1.21.90 / 819）：heightmap 是定长 256，blob hash 存在。
        // 依据：count=1 的响应 1067 字节 = 9 头 + 4 条目 + 2 长度 + 786 载荷
        //       + 1 类型 + 256 + 1 类型 + 8 hash，逐字节闭合。
        { EP_LEN, EHM_FIXED256, EB_U64  },
        { EP_LEN, EHM_FIXED256, EB_NONE },
        { EP_LEN, EHM_LEN,      EB_U64  },   // varint 长度形式的 heightmap
        { EP_LEN, EHM_LEN,      EB_NONE },
        { EP_LEN, EHM_FIXED272, EB_U64  },   // 16 行 × 17 字节
        { EP_LEN, EHM_FIXED272, EB_NONE },
        { EP_OPT, EHM_OPT,      EB_OPT  },   // 最新协议：payload/heightmap/blob 均 Optional
        { EP_OPT, EHM_OPT,      EB_NONE },
    };
    const EntryLayout* layout = nullptr;
    for (size_t li = 0; li < sizeof(kLayouts) / sizeof(kLayouts[0]); li++) {
        const EntryLayout& cand = kLayouts[li];
        if (cand.blob == EB_U64 && !cacheEnabled) continue;
        if (cand.blob == EB_NONE && cacheEnabled) continue;
        if (probe_entries(resp.data() + r.off, resp.size() - r.off, count, cand)) {
            layout = &cand;
            LOG(LOG_VERBOSE, "[SubChunk] entry layout #", (int)li, " matched");
            break;
        }
    }
    // 固定布局表全失配 -> 用「res -> 尾长」学习法再试一次（本服必需）。
    LearnedTails learned;
    if (!layout) {
        const uint8_t* ep = resp.data() + r.off;
        const size_t   en = resp.size() - r.off;
        for (int po = 0; po < 2 && !learned.ok; po++) {
            int tbl[7] = { -1, -1, -1, -1, -1, -1, -1 };
            int budget = kLearnNodeBudget;
            if (learn_tails_dfs(ep, en, 0, 0, count, tbl, (po == 1), budget)) {
                for (int k = 0; k < 7; k++) learned.len[k] = tbl[k];
                learned.payloadOpt = (po == 1);
                learned.ok = true;
                LOG(LOG_INFO, "[SubChunk] learned entry tails r1=", tbl[1], " r2=", tbl[2],
                    " r3=", tbl[3], " r4=", tbl[4], " r5=", tbl[5], " r6=", tbl[6],
                    " payloadOpt=", po);
            }
        }
    }
    if (!layout && !learned.ok) {
        LOG(LOG_WARN, "[SubChunk] no entry layout matched (count=", (int)count,
            " tail=", (int)(resp.size() - r.off), ")");
        // 解析失败要计数并熔断：这次失败不会被缓存，调用方下次扫描还会再发一遍，
        // 短时间反复请求同一批子区块会被服务端判 bad_packet（实测 13 秒 192 次即被踢）。
        {
            std::lock_guard<std::mutex> blk(s_breakerMutex);
            if (s_parseFails < kParseFailLimit) {
                ++s_parseFails;
                if (s_parseFails == kParseFailLimit) {
                    LOG(LOG_ERROR, "[SubChunk] 连续 ", (int)s_parseFails,
                        " 次解析失败，已熔断：本进程不再发送 SubChunkRequest。",
                        "插件侧实读校验会退到 hash 对账/回执校验。");
                }
            }
        }
        return false;
    }

    // 解析成功：清零熔断计数（只对「连续」失败熔断）
    {
        std::lock_guard<std::mutex> blk(s_breakerMutex);
        s_parseFails = 0;
    }

    // 注意：out/entities 里已经有命中缓存的子区块结果（函数开头已填入），这里**不能**清空，
    struct PendingBlob { uint64_t hash; int cx, cy, cz; };
    std::vector<PendingBlob> pending;

    // 尾部跳过：命中固定布局走 skip_entry_tail（能顺手拿到 blob hash），
    // 否则按学到的「res -> 尾长」直接跳过（学到的尾部语义未知，只能整体丢弃）。
    auto skip_tail = [&](uint8_t result, uint64_t* blobOut) -> bool {
        if (layout) return skip_entry_tail(r, *layout, blobOut);
        const int t = (result >= 1 && result <= 6) ? learned.len[result] : -1;
        if (t < 0) return false;
        if (!r.avail((size_t)t)) return false;
        r.skip((size_t)t);
        if (blobOut) *blobOut = 0;
        return true;
    };
    // 学到的尾部里 res=6 的形态是「03 03 + 8 字节 hash」，把 hash 捞出来才能走 blob 补拉。
    auto learned_blob = [&](uint8_t result, size_t tail_off) -> uint64_t {
        if (!learned.ok || result != 6 || learned.len[6] < 10) return 0;
        const size_t at = tail_off + 2;
        if (at + 8 > resp.size()) return 0;
        return read_u64le(resp.data() + at);
    };

    for (uint32_t i = 0; i < count; i++) {
        if (!r.avail(4)) break;
        int8_t dx = r.i8();
        int8_t dy = r.i8();
        int8_t dz = r.i8();
        uint8_t result = r.u8();
        LOG(LOG_VERBOSE, "[SubChunk] entry ", (int)i, " offset=", (int)dx, ",", (int)dy, ",", (int)dz,
            " result=", (int)result);
        if (result == 6) {  // 只有 all_air 没有 payload
            const size_t tail_at = r.off;
            if (!skip_tail(result, nullptr)) break;
            (void)tail_at;
            continue;
        }
        // payload 可能**不存在**（EP_OPT 的存在标志为 0）：这说明服务端认为客户端已缓存
        // 该子区块，只回 blob 哈希。块数据要从 ClientCacheMissResponse(136) 入库的 blob 里取。
        const uint8_t* pp = nullptr;
        size_t payload_size = 0;
        bool havePayload = true;
        const bool payloadOpt = layout ? (layout->payload == EP_OPT) : learned.payloadOpt;
        if (payloadOpt) {
            if (!r.avail(1)) break;
            havePayload = (r.u8() != 0);
        }
        if (havePayload) {
            // ⚠ 同上：用 varint_checked。截断时 r.varint() 给 0，使整条目被当成
            // 「无载荷」继续走 skip_entry_tail，并在不报错的情况下错位。
            uint64_t plen = 0;
            if (!r.varint_checked(plen)) break;
            if (!r.avail64(plen)) break;
            // 零拷贝：pp 指向 s_response 内部（本函数全程持有 s_mutex，指针稳定有效）。
            pp = r.take((size_t)plen);
            payload_size = (size_t)plen;
        }
        uint64_t blobHash = 0;
        const size_t tail_at = r.off;
        if (!skip_tail(result, &blobHash)) break;   // 固定布局：heightmap ×2 + blob hash
        if (!layout) blobHash = learned_blob(result, tail_at);

        const int cx = ox + dx;
        const int cy = oy + dy;
        const int cz = oz + dz;
        // 本子区块的解析结果先收集到局部容器：解析完立即入缓存，再并入调用方的 out。
        std::vector<BlockData>   chunkBlocks;
        std::vector<BlockEntity> chunkEntities;
        // haveStorage：这个子区块的**块存储**（palette + 索引）是否真的到手。
        // 只有块存储能列出「除方块实体以外的方块」—— 进服前放好的**空箱子**正是靠它
        // 才看得见：空箱子没有物品、实体 NBT 也可能根本不下发。
        bool haveStorage = false;
        bool gotData = false;

        // ① blob（136）优先。块数据通常只在这里；174 的 0x0A 载荷往往只有方块实体。
        //    旧实现「载荷解出实体就不再碰 blob」，于是空箱子所在的子区块只缓存了实体方块，
        //    其余坐标被当成空气 —— 用户实测「放入一个物品后才找得到箱子」。
        std::vector<uint8_t> blob;
        const bool blobCached = (blobHash != 0) && GetCachedBlob(blobHash, blob) && !blob.empty();
        if (blobCached) {
            std::vector<BlockData>   bb;
            std::vector<BlockEntity> be;
            bool st = false;
            if (DecodeAny(blob.data(), blob.size(), cx, cy, cz, bb, be, st)) {
                gotData = true;
                haveStorage = haveStorage || st;
                for (size_t k = 0; k < bb.size(); k++) MergeBlock(chunkBlocks, std::move(bb[k]));
                chunkEntities.insert(chunkEntities.end(), be.begin(), be.end());
            }
        }

        // ② 174 直接下发的载荷：无论 blob 解得怎样都合并进来（实体数据常只在这里）。
        if (pp && payload_size >= 3) {
            std::vector<BlockData>   pb;
            std::vector<BlockEntity> pe;
            bool st = false;
            if (DecodeAny(pp, payload_size, cx, cy, cz, pb, pe, st)) {
                gotData = true;
                haveStorage = haveStorage || st;
                for (size_t k = 0; k < pb.size(); k++) MergeBlock(chunkBlocks, std::move(pb[k]));
                chunkEntities.insert(chunkEntities.end(), pe.begin(), pe.end());
            }
        }

        // ③ 缺块存储、blob 又不在本地 → 记下来，循环结束后发 135 补拉。
        const bool needBlob = !haveStorage && blobHash != 0 && !blobCached;
        if (needBlob) pending.push_back(PendingBlob{ blobHash, cx, cy, cz });

        if (!gotData) {
            if (needBlob) continue;   // 留给循环后的 blob 补拉
            // 解不出来就**不要**入缓存：把「未知」写成空子区块会让 TryGetCachedBlock
            // 直接判定该处为空气（正是已存在方块查不到的另一半成因）。
            std::vector<uint8_t> head;
            if (pp && payload_size) head.assign(pp, pp + (payload_size < 24 ? payload_size : 24));
            LOG(LOG_VERBOSE, "[SubChunk] entry off=", (int)dx, ",", (int)dy, ",", (int)dz,
                " undecoded: payload=", (int)payload_size, " blob=", (blobHash != 0 ? 1 : 0),
                " head=", hex_head(head, 24));
            continue;
        }
        // 只有实体、没有块存储 → partial：未命中坐标仍属未知，查询会走网络而不是当空气。
        CacheSubChunk(cx, cy, cz, chunkBlocks, chunkEntities, !haveStorage);
        // 入缓存已是一次拷贝；并入 out 时用移动迭代器 —— BlockData 里的两个
        // std::string 直接把缓冲交出去，不再为每个方块各做两次堆分配。
        out.insert(out.end(),
                   std::make_move_iterator(chunkBlocks.begin()),
                   std::make_move_iterator(chunkBlocks.end()));
        entities.insert(entities.end(),
                        std::make_move_iterator(chunkEntities.begin()),
                        std::make_move_iterator(chunkEntities.end()));
    }
    // ③ blob 补拉：用 135 直接把缺失的 blob 要回来，等 136 入库后就地解码。
    //    这是「机器人进服前已经放好的箱子/铁砧」的兜底路径，不再依赖 LevelChunk。
    if (!pending.empty()) {
        std::vector<uint64_t> want;
        for (size_t i = 0; i < pending.size(); i++) {
            if (std::find(want.begin(), want.end(), pending[i].hash) == want.end()) {
                want.push_back(pending[i].hash);
            }
        }
        std::vector<uint8_t> miss;
        write_varint(miss, 135);
        write_varint(miss, want.size());   // misses
        write_varint(miss, 0);             // haves
        for (size_t i = 0; i < want.size(); i++) {
            for (int b = 0; b < 8; b++) miss.push_back((uint8_t)(want[i] >> (b * 8)));
        }
        // 发送必须在锁外（与 175 同理：OnPacket 要拿 s_mutex）
        lk.unlock();
        conn->WritePacket(miss);
        lk.lock();

        // 等 136 把 blob 放进缓存：事件唤醒，不再 5ms 轮询。
        // 136 走 s_blobMutex（与 s_mutex 无嵌套关系），所以这里必须先放掉 s_mutex
        // 再等 —— 否则收包线程解析 136 时会被 s_mutex 挡住，等的人永远等不到。
        lk.unlock();
        const bool blobAll = WaitCachedBlobs(want, kBlobFetchWaitMs);
        lk.lock();
        size_t got = 0;
        for (size_t i = 0; i < want.size(); i++) {
            if (HasCachedBlob(want[i])) got++;
        }
        const int waited = blobAll ? 0 : kBlobFetchWaitMs;

        size_t decodedCount = 0;
        for (size_t i = 0; i < pending.size(); i++) {
            std::vector<uint8_t> b;
            if (!GetCachedBlob(pending[i].hash, b) || b.empty()) continue;
            std::vector<BlockData>   cb;
            std::vector<BlockEntity> ce;
            bool st = false;
            if (!DecodeAny(b.data(), b.size(), pending[i].cx, pending[i].cy, pending[i].cz,
                           cb, ce, st)) {
                continue;
            }
            CacheSubChunk(pending[i].cx, pending[i].cy, pending[i].cz, cb, ce, !st);
            out.insert(out.end(),
                       std::make_move_iterator(cb.begin()),
                       std::make_move_iterator(cb.end()));
            entities.insert(entities.end(),
                            std::make_move_iterator(ce.begin()),
                            std::make_move_iterator(ce.end()));
            decodedCount++;
        }
        // 扫描时偶尔会缺 blob（例如服务端还没回 136），这条不算异常；节流避免每次扫描刷屏。
        static uint64_t s_blobFetchLogs = 0;
        if (++s_blobFetchLogs <= 3 || (s_blobFetchLogs % 50) == 0) {
            LOG(LOG_INFO, "[SubChunk] blob fetch: want=", (int)want.size(), " got=", (int)got,
                " decoded=", (int)decodedCount, " waitedMs=", waited);
        }
    }

    LOG(LOG_VERBOSE, "[SubChunk] parsed blocks=", (int)out.size(),
        " entities=", (int)entities.size());
    return true;
}

// 兼容重载：丢弃方块实体
bool SubChunkClient::RequestBlocks(int ox, int oy, int oz,
                                   const std::vector<std::array<int8_t, 3>>& offsets,
                                   std::vector<BlockData>& out,
                                   int timeout_ms) {
    std::vector<BlockEntity> entities;
    return RequestBlocks(ox, oy, oz, offsets, out, entities, timeout_ms);
}

// 辅助: 查找并加入(内部在 cpp 实现,声明在头文件外)
void SubChunkClient::AddBlock(std::vector<BlockData>& out, int x, int y, int z, uint32_t hash) {
    std::string name, states;
    if (!Lookup(hash, name, states)) return;
    if (name == "minecraft:air" || name == "minecraft:cave_air" ||
        name == "minecraft:void_air") return;
    out.push_back({ x, y, z, name, states, hash });
}

void SubChunkClient::AddBlocks(std::vector<BlockData>& out, int sx, int sy, int sz,
                               uint32_t single_hash, const std::vector<uint32_t>& palette) {
    std::string name, states;
    if (!Lookup(single_hash, name, states)) return;
    if (name == "minecraft:air" || name == "minecraft:cave_air" ||
        name == "minecraft:void_air") return;
    for (int lx = 0; lx < 16; lx++)
        for (int ly = 0; ly < 16; ly++)
            for (int lz = 0; lz < 16; lz++)
                out.push_back({ sx * 16 + lx, sy * 16 + ly, sz * 16 + lz, name, states, single_hash });
}
