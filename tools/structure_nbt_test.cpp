// M47（结构请求 132/133）对照实验。
//
// 被测对象（真身，不是复刻）
// --------------------------
//   application/Packets/StructureTemplateDataRequest.cpp   Serializ()  —— 132 线格式
//   application/Packets/StructureTemplateDataResponse.cpp  Deserializ() —— 133 线格式
//                                                          DecodeStructureTag() —— 结构 NBT 解码
//
// 参考侧（本文件内**另写**，与真身零代码共享）
// ------------------------------------------------
//   * `RefReader`：手写 varint(LEB128) / zigzag / UTF-8 串 / u8 / f32le / u32le / vec3 解码器，
//     **不使用工程的 BinaryReader**。用它逐字段读回 132 的字节流 ⇒ 字段顺序与编码方式
//     （尤其「包头是 varint」「LastEditingPlayerUniqueID 是 zigzag64」两条）靠独立实现交叉验证。
//   * `RefLinIndex`：用「三重循环枚举」而不是除法取模来建立 下标 -> 相对坐标 的映射
//     （真身 `IndexToAbsolute` 走 i/plane、i%plane 的 divmod 路线）。
//   * 133 的字节流由本文件**手工拼**（varint 长度前缀 + 名字 + success + NBT + response_type），
//     不经过工程的 BinaryWriter。
//   * 结构 NBT 的字节流用 `nbt::Write` 生成 —— 那是**另一个子系统**（有它自己的
//     tools/nbt_roundtrip_test.cpp 交叉验证），与「结构语义解码」正交。
//
// 覆盖的关键契约
// --------------
//   1. 132 的包头必须是 2 字节 varint `84 01`（132 > 127）。写成 WriteUInt8(ID()) 只会发
//      `84`，其最高位是「继续位」⇒ 服务端会去读不存在的第二字节 ⇒ 整包错位。
//      ⚠ 本缺陷的偏差是**确定性且完全可观测**的（1 字节 vs 2 字节），独立解码器一次就能证伪，
//      因此不需要像 packetbuffer_cap_test 那样另生成「修复前副本」双跑。
//   2. LastEditingPlayerUniqueID 用**负数**取值：zigzag64 与 varuint64 在负数上分道扬镳，
//      只有真的走 zigzag 才能读回原值。
//   3. 133 的 NBT 段长度 = 「剩余 - 1」（末字节是 response_type）。本文件刻意在
//      **NBT 之后**多塞 response_type，验证末字节不被吃进 NBT。
//   4. 方块实体坐标**由线性下标反推**，不采信 block_entity_data 里的 x/y/z
//      —— 测试数据里故意写入错得离谱的 x/y/z。
//   5. 负例：截断 / size 非正 / block_indices 长度 != 三元积 / 层数不足 / 非数字键 / 下标越界。
//      「长度不等」必须**判失败**而不是继续算坐标：静默给出错误坐标比取不到更糟。
//
// 未能覆盖（如实登记，不假装做了）
// --------------------------------
//   Core/StructureRequestManager 的**配对/超时**逻辑无法在此测：`Request()` 需要
//   一个真实的 `ConnectInstance*`（SLikeNet 协议栈），本实验的链接清单里没有它。
//   该部分的保护落在守门器 tools/_audit_structreq.py（注册点 / 清理点静态判据）。
//   被真正验证的是配对的**键**：133 的 `StructureName` 必须逐字节原样读回（见用例 1/3）。
//
// 用法：bash tools/structure_nbt_test.sh      （或 tools/CMakeLists.txt 的 structure_nbt 目标）
// 退出码：0 = 全部符合预期；1 = 有 FAIL。

#include "StructureTemplateDataRequest.h"
#include "StructureTemplateDataResponse.h"
#include "NbtIo.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

static int g_ok = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& name, const std::string& extra = "")
{
    if (cond) {
        ++g_ok;
        std::printf("[ OK ] %s\n", name.c_str());
    } else {
        ++g_fail;
        std::printf("[FAIL] %s%s%s\n", name.c_str(),
                    extra.empty() ? "" : "  << ", extra.c_str());
    }
}

static void checkEqI(int64_t got, int64_t want, const std::string& name)
{
    check(got == want, name, "got=" + std::to_string(got) + " want=" + std::to_string(want));
}

static void checkEqS(const std::string& got, const std::string& want, const std::string& name)
{
    check(got == want, name, "got=\"" + got + "\" want=\"" + want + "\"");
}

// ===========================================================================
//  独立参考实现：varint / zigzag / 基本类型（**不使用工程的 BinaryReader**）
// ===========================================================================
namespace ref {

struct Reader {
    const std::vector<uint8_t>* b = nullptr;
    size_t i = 0;
    bool   bad = false;

    Reader(const std::vector<uint8_t>& v) : b(&v) {}

    size_t remaining() const { return b->size() - i; }

    uint8_t u8()
    {
        if (i >= b->size()) { bad = true; return 0; }
        return (*b)[i++];
    }

    uint64_t varuint()
    {
        uint64_t r = 0;
        int shift = 0;
        for (;;) {
            if (i >= b->size()) { bad = true; return r; }
            const uint8_t c = (*b)[i++];
            r |= static_cast<uint64_t>(c & 0x7Fu) << shift;
            if ((c & 0x80u) == 0) break;
            shift += 7;
            if (shift > 63) { bad = true; return r; }
        }
        return r;
    }

    // zigzag 解码：u = (v << 1) ^ (v >> 63) 的逆
    int64_t varint64()
    {
        const uint64_t u = varuint();
        return static_cast<int64_t>((u >> 1) ^ (0ULL - (u & 1ULL)));
    }

    int32_t varint32() { return static_cast<int32_t>(varint64()); }

    uint32_t u32le()
    {
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) v |= static_cast<uint32_t>(u8()) << (8 * k);
        return v;
    }

    float f32le()
    {
        const uint32_t bits = u32le();
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }

    struct Vec3f { float x, y, z; };

    Vec3f vec3() { return Vec3f{f32le(), f32le(), f32le()}; }

    std::string str()
    {
        const uint64_t n = varuint();
        if (i + n > b->size()) { bad = true; return std::string(); }
        std::string s(reinterpret_cast<const char*>(b->data() + i), static_cast<size_t>(n));
        i += static_cast<size_t>(n);
        return s;
    }

    // UBlockPos：x = zigzag32 / y = varuint32 / z = zigzag32（见 BinaryWriter.cpp:68）
    void ublockpos(int64_t& x, uint64_t& y, int64_t& z)
    {
        x = varint64();
        y = varuint();
        z = varint64();
    }
};

// 线性下标 -> 相对坐标（**枚举法**，与真身的 divmod 实现走不同的代码路径）。
// 下标约定取自 neomega `DecodedStructure.IndexOfRelativePos`：i = rz + ry*sizeZ + rx*sizeY*sizeZ。
struct Pos3 { int64_t x, y, z; };

static std::vector<Pos3> RefLinIndex(int64_t sx, int64_t sy, int64_t sz)
{
    std::vector<Pos3> table(static_cast<size_t>(sx * sy * sz));
    size_t n = 0;
    for (int64_t rx = 0; rx < sx; ++rx)
        for (int64_t ry = 0; ry < sy; ++ry)
            for (int64_t rz = 0; rz < sz; ++rz)
                table[static_cast<size_t>(rz + ry * sz + rx * sy * sz)] = Pos3{rx, ry, rz};
    (void)n;
    return table;
}

} // namespace ref

// ===========================================================================
//  NBT 构造助手（用 nbt::Tag 的公开工厂）
// ===========================================================================
static nbt::Tag TComp(std::initializer_list<std::pair<std::string, nbt::Tag>> items)
{
    nbt::Tag::Compound c;
    for (const auto& kv : items) c.emplace(kv.first, kv.second);
    return nbt::Tag::FromCompound(std::move(c));
}

static nbt::Tag LInt(std::initializer_list<int32_t> v)
{
    nbt::Tag::List l;
    for (int32_t x : v) l.push_back(nbt::Tag::FromInt(x));
    return nbt::Tag::FromList(nbt::Type::Int, std::move(l));
}

static nbt::Tag LOfList(std::vector<nbt::Tag> v)
{
    return nbt::Tag::FromList(nbt::Type::List, std::move(v));
}

// 拼 133 的字节流（**手工**，不用 BinaryWriter）：
//   name(varint 长度 + UTF-8) | success(u8) | [NBT] | response_type(u8)
static std::vector<uint8_t> Build133(const std::string& name, bool success,
                                     const std::vector<uint8_t>& nbtBytes, uint8_t respType)
{
    std::vector<uint8_t> out;
    uint64_t n = name.size();
    do {
        uint8_t byte = static_cast<uint8_t>(n & 0x7Fu);
        n >>= 7;
        if (n != 0) byte |= 0x80u;
        out.push_back(byte);
    } while (n != 0);
    out.insert(out.end(), name.begin(), name.end());
    out.push_back(success ? 1u : 0u);
    if (success) out.insert(out.end(), nbtBytes.begin(), nbtBytes.end());
    out.push_back(respType);
    return out;
}

// 一个内容已知、可完全手算的结构 NBT：
//   size = 2x2x2，origin = (100, 64, -20)
//   palette: [0]=air / [1]=command_block / [2]=chest
//   foreground: 下标 1 -> 1（命令块），下标 7 -> 2（箱子），其余 0（空气）
//   block_position_data: "1" 与 "7" 带 block_entity_data（**x/y/z 故意填错**），
//                        "abc" 非数字键（必须被忽略），"99" 越界下标（必须被丢弃）
static nbt::Tag MakeValidStructure()
{
    nbt::Tag::List fg;
    for (int i = 0; i < 8; ++i) fg.push_back(nbt::Tag::FromInt((i == 1) ? 1 : (i == 7) ? 2 : 0));
    nbt::Tag::List bg;
    for (int i = 0; i < 8; ++i) bg.push_back(nbt::Tag::FromInt(0));

    nbt::Tag::List palette;
    palette.push_back(TComp({
        {"name", nbt::Tag::FromString("minecraft:air")},
        {"states", TComp({})},
        {"val", nbt::Tag::FromShort(0)}}));
    palette.push_back(TComp({
        {"name", nbt::Tag::FromString("minecraft:command_block")},
        {"states", TComp({{"facing_direction", nbt::Tag::FromInt(0)},
                          {"conditional_bit", nbt::Tag::FromByte(0)}})},
        {"val", nbt::Tag::FromShort(1)}}));
    palette.push_back(TComp({
        {"name", nbt::Tag::FromString("minecraft:chest")},
        {"states", TComp({{"facing_direction", nbt::Tag::FromInt(3)}})},
        {"val", nbt::Tag::FromShort(2)}}));

    nbt::Tag::Compound bpd;

    // 下标 1 —— 命令块。x/y/z 填 999，用来证明坐标来自下标而不是这三个字段。
    bpd.emplace("1", TComp({
        {"block_entity_data", TComp({
            {"id", nbt::Tag::FromString("CommandBlock")},
            {"Command", nbt::Tag::FromString("say hi")},
            {"CustomName", nbt::Tag::FromString("nm")},
            {"isPowered", nbt::Tag::FromByte(0)},
            {"x", nbt::Tag::FromInt(999)}, {"y", nbt::Tag::FromInt(999)},
            {"z", nbt::Tag::FromInt(999)}})}}));

    // 下标 7 —— 箱子。x/y/z 填 -777。
    bpd.emplace("7", TComp({
        {"block_entity_data", TComp({
            {"id", nbt::Tag::FromString("Chest")},
            {"x", nbt::Tag::FromInt(-777)}, {"y", nbt::Tag::FromInt(-777)},
            {"z", nbt::Tag::FromInt(-777)},
            {"Items", nbt::Tag::FromList(nbt::Type::Compound, {})}})}}));

    // 非数字键：不属于本格式，必须被忽略（不得抛异常、不得计数）
    bpd.emplace("abc", TComp({
        {"block_entity_data", TComp({{"id", nbt::Tag::FromString("Bogus")}})}}));

    // 越界下标（size 三元积 = 8）：必须被丢弃，不得错算成某个真实位置
    bpd.emplace("99", TComp({
        {"block_entity_data", TComp({{"id", nbt::Tag::FromString("OutOfRange")}})}}));

    const nbt::Tag def = TComp({
        {"block_palette", nbt::Tag::FromList(nbt::Type::Compound, std::move(palette))},
        {"block_position_data", nbt::Tag::FromCompound(std::move(bpd))}});

    return TComp({
        {"format_version", nbt::Tag::FromInt(1)},
        {"size", LInt({2, 2, 2})},
        {"structure_world_origin", LInt({100, 64, -20})},
        {"structure", TComp({
            {"block_indices", LOfList({nbt::Tag::FromList(nbt::Type::Int, std::move(fg)),
                                       nbt::Tag::FromList(nbt::Type::Int, std::move(bg))})},
            {"palette", TComp({{"default", def}})}})}});
}

static std::vector<uint8_t> NbtBytes(const nbt::Tag& t, bool& ok)
{
    const nbt::WriteResult wr = nbt::Write(t, "structure", nbt::Encoding::NetworkLittleEndian);
    ok = static_cast<bool>(wr);
    return ok ? wr.data : std::vector<uint8_t>();
}

// ===========================================================================
//  用例 1：132 线格式 —— 独立解码器逐字段读回
// ===========================================================================
static void Test132WireFormat()
{
    std::printf("\n-- 132 (StructureTemplateDataRequest) 线格式 --\n");

    StructureTemplateDataRequest req;
    checkEqI(req.ID(), 132, "132: ID() == 132");

    req.StructureName             = "vecStruct7";
    req.Position                  = BlockPos{100, 64, -20};      // z 为负 ⇒ 走 zigzag
    req.PaletteName               = "default";
    req.IgnoreEntities            = false;                        // 与默认值相反，避免「默认值巧合通过」
    req.IgnoreBlocks              = true;
    req.AllowNonTickingChunks     = false;
    req.Size                      = BlockPos{2, 3, 4};
    req.Offset                    = BlockPos{-1, 0, 5};
    req.LastEditingPlayerUniqueID = -1234567890123LL;             // 负数 ⇒ 只有 zigzag 才读得回
    req.Rotation                  = 3;
    req.Mirror                    = 1;
    req.AnimationMode             = 2;
    req.AnimationDuration         = 1.5f;
    req.Integrity                 = 100.0f;
    req.Seed                      = 0xDEADBEEFu;
    req.Pivot                     = Vec3{1.5f, -2.25f, 0.5f};
    req.RequestType               = 1;

    const std::vector<uint8_t> buf = req.Serializ();

    // ---- 包头：必须 2 字节 varint ----
    check(buf.size() >= 2 && buf[0] == 0x84 && buf[1] == 0x01,
          "132: 包头是 2 字节 varint 84 01（132 > 127）",
          buf.size() >= 2 ? ("前两字节 " + std::to_string(buf[0]) + " " + std::to_string(buf[1]))
                          : ("size=" + std::to_string(buf.size())));

    ref::Reader r(buf);

    // 用独立解码器读包头（而不是硬比字节）：既验证 2 字节，也验证 varint 语义
    const uint64_t hdr = r.varuint();
    checkEqI(static_cast<int64_t>(hdr), 132, "132: 独立 varint 解码器读出的包头 == 132");
    checkEqI(static_cast<int64_t>(r.i), 2, "132: 包头恰好占 2 字节");

    checkEqS(r.str(), "vecStruct7", "132: structure_name");

    int64_t px = 0, pz = 0;
    uint64_t py = 0;
    r.ublockpos(px, py, pz);
    checkEqI(px, 100, "132: position.x (zigzag32)");
    checkEqI(static_cast<int64_t>(py), 64, "132: position.y (varuint32)");
    checkEqI(pz, -20, "132: position.z (zigzag32，负值)");

    checkEqS(r.str(), "default", "132: settings.palette_name");
    checkEqI(r.u8(), 0, "132: settings.ignore_entities (false)");
    checkEqI(r.u8(), 1, "132: settings.ignore_blocks (true)");
    checkEqI(r.u8(), 0, "132: settings.allow_non_ticking_chunks (false)");

    r.ublockpos(px, py, pz);
    checkEqI(px, 2, "132: settings.size.x");
    checkEqI(static_cast<int64_t>(py), 3, "132: settings.size.y");
    checkEqI(pz, 4, "132: settings.size.z");

    r.ublockpos(px, py, pz);
    checkEqI(px, -1, "132: settings.offset.x");
    checkEqI(static_cast<int64_t>(py), 0, "132: settings.offset.y");
    checkEqI(pz, 5, "132: settings.offset.z");

    checkEqI(r.varint64(), -1234567890123LL,
             "132: last_editing_player_unique_id 是 zigzag64（负值可回读）");
    checkEqI(r.u8(), 3, "132: settings.rotation");
    checkEqI(r.u8(), 1, "132: settings.mirror");
    checkEqI(r.u8(), 2, "132: settings.animation_mode");
    check(std::fabs(r.f32le() - 1.5f) < 1e-9f, "132: settings.animation_duration == 1.5");
    check(std::fabs(r.f32le() - 100.0f) < 1e-6f, "132: settings.integrity == 100");
    checkEqI(static_cast<int64_t>(r.u32le()), 0xDEADBEEFu, "132: settings.seed");

    const ref::Reader::Vec3f piv = r.vec3();
    check(std::fabs(piv.x - 1.5f) < 1e-9f && std::fabs(piv.y + 2.25f) < 1e-9f &&
          std::fabs(piv.z - 0.5f) < 1e-9f,
          "132: settings.pivot == (1.5, -2.25, 0.5)");

    checkEqI(r.u8(), 1, "132: request_type");

    // 「无尾随字段」：读完 request_type 必须正好到末尾
    check(!r.bad && r.remaining() == 0,
          "132: 独立解码器把整包**恰好**读完（无尾随字段）",
          "remaining=" + std::to_string(r.remaining()) + (r.bad ? " (reader bad)" : ""));

    // 空串名字也要能编（WriteStringUTF 对空串写单个 0x00）
    StructureTemplateDataRequest req2;
    req2.StructureName = "";
    const std::vector<uint8_t> buf2 = req2.Serializ();
    ref::Reader r2(buf2);
    r2.varuint();
    checkEqS(r2.str(), "", "132: 空 structure_name 可回读（空串 = 单个 0x00）");
}

// ===========================================================================
//  用例 2：133 成功路径 + 结构 NBT 解码
// ===========================================================================
static void Test133Decode()
{
    std::printf("\n-- 133 (StructureTemplateDataResponse) 解码 --\n");

    bool nbtOk = false;
    const std::vector<uint8_t> nbtBytes = NbtBytes(MakeValidStructure(), nbtOk);
    check(nbtOk, "133: 测试用结构 NBT 可序列化（nbt::Write）");

    std::vector<uint8_t> pkt = Build133("vecStruct7", true, nbtBytes, 2 /*kResponseQuery*/);

    StructureTemplateDataResponse resp;
    checkEqI(resp.ID(), 133, "133: ID() == 133");
    resp.Deserializ(pkt);

    checkEqS(resp.StructureName, "vecStruct7",
             "133: structure_name 逐字节原样读回（这就是配对键）");
    check(resp.Success, "133: success == true");
    checkEqI(resp.ResponseType, 2, "133: response_type 取自**最后一字节**（未被吃进 NBT）");
    check(resp.NBTParsed, "133: NBT 段解析成功", resp.Error);
    check(resp.Error.empty(), "133: Error 为空", resp.Error);

    const DecodedStructure& d = resp.Decoded;
    check(d.ok, "133: 结构解码成功", d.error);
    checkEqI(d.formatVersion, 1, "133: format_version");
    checkEqI(d.sizeX, 2, "133: size[0]");
    checkEqI(d.sizeY, 2, "133: size[1]");
    checkEqI(d.sizeZ, 2, "133: size[2]");
    checkEqI(d.originX, 100, "133: origin[0]");
    checkEqI(d.originY, 64, "133: origin[1]");
    checkEqI(d.originZ, -20, "133: origin[2]（负值可读）");

    checkEqI(static_cast<int64_t>(d.palette.size()), 3, "133: palette 条目数");
    checkEqS(d.palette.size() > 1 ? d.palette[1].name : std::string(),
             "minecraft:command_block", "133: palette[1].name");
    checkEqS(d.palette.size() > 2 && d.palette[2].states.count("facing_direction")
                ? d.palette[2].states.at("facing_direction") : std::string(),
             "3", "133: palette[2].states.facing_direction == \"3\"（原始值，无 SNBT 后缀）");

    checkEqI(static_cast<int64_t>(d.foreground.size()), 8, "133: foreground 长度 == 2*2*2");
    checkEqI(static_cast<int64_t>(d.background.size()), 8, "133: background 长度 == 2*2*2");
    checkEqI(d.foreground[1], 1, "133: foreground[1] == 1");
    checkEqI(d.foreground[7], 2, "133: foreground[7] == 2");
    checkEqI(d.foreground[0], 0, "133: foreground[0] == 0");

    // ---- 下标 -> 绝对坐标：与独立枚举法交叉验证 ----
    const std::vector<ref::Pos3> table = ref::RefLinIndex(2, 2, 2);
    bool coordMatch = true;
    std::string firstBad;
    for (int i = 0; i < 8; ++i) {
        int32_t ax = 0, ay = 0, az = 0;
        if (!d.IndexToAbsolute(i, ax, ay, az)) { coordMatch = false; firstBad = "IndexToAbsolute 失败 @" + std::to_string(i); break; }
        const int64_t wantX = 100 + table[static_cast<size_t>(i)].x;
        const int64_t wantY = 64 + table[static_cast<size_t>(i)].y;
        const int64_t wantZ = -20 + table[static_cast<size_t>(i)].z;
        if (ax != wantX || ay != wantY || az != wantZ) {
            coordMatch = false;
            firstBad = "i=" + std::to_string(i) + " got(" + std::to_string(ax) + "," +
                       std::to_string(ay) + "," + std::to_string(az) + ") want(" +
                       std::to_string(wantX) + "," + std::to_string(wantY) + "," +
                       std::to_string(wantZ) + ")";
            break;
        }
    }
    check(coordMatch, "133: 8 个下标 -> 绝对坐标与独立枚举法逐项一致", firstBad);

    // ---- 三个访问器必须互相自洽（任一个写错都会在这里现形）----
    bool selfConsistent = true;
    std::string scBad;
    for (int i = 0; i < 8; ++i) {
        int32_t ax = 0, ay = 0, az = 0;
        d.IndexToAbsolute(i, ax, ay, az);
        if (d.ForegroundIndexAt(ax, ay, az) != d.foreground[static_cast<size_t>(i)]) {
            selfConsistent = false;
            scBad = "i=" + std::to_string(i);
            break;
        }
        const std::string nm = d.BlockNameAt(ax, ay, az);
        const int32_t pi = d.foreground[static_cast<size_t>(i)];
        if (pi >= 0 && static_cast<size_t>(pi) < d.palette.size() && nm != d.palette[static_cast<size_t>(pi)].name) {
            selfConsistent = false;
            scBad = "name mismatch @i=" + std::to_string(i);
            break;
        }
    }
    check(selfConsistent,
          "133: IndexToAbsolute / ForegroundIndexAt / BlockNameAt 三者互洽（8 个位置全过）",
          scBad);

    checkEqS(d.BlockNameAt(101, 65, -19), "minecraft:chest", "133: BlockNameAt(下标7) == chest");
    checkEqS(d.BlockNameAt(100, 64, -20), "minecraft:air", "133: BlockNameAt(下标0) == air");
    checkEqS(d.BlockNameAt(999, 999, 999), "", "133: 区域外坐标 -> 空串（不是乱码方块名）");

    // ---- 方块实体：坐标必须来自下标，而不是 NBT 里的 x/y/z ----
    checkEqI(static_cast<int64_t>(d.blockEntities.size()), 2,
             "133: 方块实体条目数 == 2（非数字键与越界下标都被丢弃）");

    const DecodedStructure::BlockEntity* be1 = d.FindBlockEntity(100, 64, -19);
    check(be1 != nullptr, "133: 下标 1 的方块实体落在 (100,64,-19)（由下标反推，非 NBT 里的 999）");
    if (be1) {
        checkEqS(be1->GetString("id"), "CommandBlock", "133: block_entity_data.id");
        checkEqS(be1->GetString("Command"), "say hi",
                 "133: Command 是**原始值**（不带 SNBT 引号）");
        checkEqS(be1->GetString("CustomName"), "nm", "133: CustomName");
        checkEqS(be1->GetString("isPowered"), "0", "133: Byte 字段转十进制字符串");
        checkEqS(be1->GetString("no_such_field"), "", "133: 不存在的字段 -> 空串");
        checkEqI(be1->x, 100, "133: be.x 来自下标");
        checkEqI(be1->y, 64, "133: be.y 来自下标");
        checkEqI(be1->z, -19, "133: be.z 来自下标");
    }

    const DecodedStructure::BlockEntity* beBad = d.FindBlockEntity(999, 999, 999);
    check(beBad == nullptr, "133: 位置 (999,999,999) **没有**方块实体（错坐标未被采信）");

    const DecodedStructure::BlockEntity* be7 = d.FindBlockEntity(101, 65, -19);
    check(be7 != nullptr && be7->GetString("id") == "Chest",
          "133: 下标 7 的方块实体（x/y/z 填了 -777 仍被正确归位）");

    // ---- 成功但 NBT 段缺失（Success=true 却没有任何 NBT 字节）----
    {
        std::vector<uint8_t> pkt2 = Build133("vecBad", true, {}, 2);
        StructureTemplateDataResponse r2;
        r2.Deserializ(pkt2);
        check(r2.Success && !r2.Decoded.ok && r2.Error.find("truncated") != std::string::npos,
              "133: success=true 但负载截断 -> 明确报 truncated，不当成空结构成功", r2.Error);
    }

    // ---- success=false：不带 NBT，但 response_type 仍存在 ----
    {
        std::vector<uint8_t> pkt3 = Build133("vecFail", false, {}, 3);
        StructureTemplateDataResponse r3;
        r3.Deserializ(pkt3);
        check(!r3.Success && !r3.Decoded.ok, "133: success=false -> 不解码结构");
        checkEqI(r3.ResponseType, 3, "133: success=false 时 response_type 仍被读走");
        checkEqS(r3.StructureName, "vecFail", "133: success=false 时名字仍被读出（可用于配对）");
    }
}

// ===========================================================================
//  用例 3：结构解码的负例（必须失败，且理由具体）
// ===========================================================================
static void TestDecodeNegatives()
{
    std::printf("\n-- 结构 NBT 解码负例 --\n");

    auto decode = [](const nbt::Tag& t, DecodedStructure& out) {
        return DecodeStructureTag(t, out);
    };

    // (a) 根不是 Compound
    {
        DecodedStructure out;
        const bool ok = decode(nbt::Tag::FromInt(5), out);
        check(!ok && out.error.find("not a TAG_Compound") != std::string::npos,
              "负例: 根不是 Compound -> 失败", out.error);
    }

    // (b) size 非正
    {
        DecodedStructure out;
        const nbt::Tag t = TComp({
            {"size", LInt({0, 2, 2})},
            {"structure_world_origin", LInt({0, 0, 0})}});
        const bool ok = decode(t, out);
        check(!ok && out.error.find("size must be positive") != std::string::npos,
              "负例: size 含 0 -> 失败（不做除零/空数组）", out.error);
    }

    // (c) 缺 structure 复合
    {
        DecodedStructure out;
        const nbt::Tag t = TComp({
            {"size", LInt({1, 1, 1})},
            {"structure_world_origin", LInt({0, 0, 0})}});
        const bool ok = decode(t, out);
        check(!ok && out.error.find("missing 'structure' compound") != std::string::npos,
              "负例: 缺 structure -> 失败", out.error);
    }

    // (d) block_indices 只有 1 层
    {
        DecodedStructure out;
        const nbt::Tag t = TComp({
            {"size", LInt({1, 1, 1})},
            {"structure_world_origin", LInt({0, 0, 0})},
            {"structure", TComp({
                {"block_indices", LOfList({LInt({0})})}})}});
        const bool ok = decode(t, out);
        check(!ok && out.error.find("2 layers") != std::string::npos,
              "负例: block_indices 只有 1 层 -> 失败", out.error);
    }

    // (e) block_indices 长度 != size 三元积 —— **最危险的一类**：
    //     若放行，下标反推会静默给出错误坐标。必须判失败。
    {
        DecodedStructure out;
        const nbt::Tag t = TComp({
            {"format_version", nbt::Tag::FromInt(1)},
            {"size", LInt({2, 2, 2})},
            {"structure_world_origin", LInt({0, 0, 0})},
            {"structure", TComp({
                {"block_indices", LOfList({LInt({0, 1, 2}), LInt({0, 0, 0})})},
                {"palette", TComp({{"default", TComp({})}})}})}});
        const bool ok = decode(t, out);
        check(!ok && out.error.find("!= size product") != std::string::npos,
              "负例: block_indices 长度 != size 三元积 -> 判失败（不得静默错算坐标）", out.error);
    }

    // (f) block_indices 元素是非整数
    {
        DecodedStructure out;
        nbt::Tag::List bad;
        bad.push_back(nbt::Tag::FromString("oops"));
        const nbt::Tag t = TComp({
            {"size", LInt({1, 1, 1})},
            {"structure_world_origin", LInt({0, 0, 0})},
            {"structure", TComp({
                {"block_indices", LOfList({nbt::Tag::FromList(nbt::Type::String, std::move(bad)),
                                           LInt({0})})},
                {"palette", TComp({{"default", TComp({})}})}})}});
        const bool ok = decode(t, out);
        check(!ok && out.error.find("non-integer element") != std::string::npos,
              "负例: block_indices 含字符串元素 -> 失败", out.error);
    }

    // (g) 缺 palette.default
    {
        DecodedStructure out;
        const nbt::Tag t = TComp({
            {"size", LInt({1, 1, 1})},
            {"structure_world_origin", LInt({0, 0, 0})},
            {"structure", TComp({
                {"block_indices", LOfList({LInt({0}), LInt({0})})}})}});
        const bool ok = decode(t, out);
        check(!ok && out.error.find("palette.default") != std::string::npos,
              "负例: 缺 palette.default -> 失败", out.error);
    }

    // (h) 成功路径本身：最小合法结构（1x1x1、无方块实体）
    {
        DecodedStructure out;
        const nbt::Tag t = TComp({
            {"format_version", nbt::Tag::FromInt(1)},
            {"size", LInt({1, 1, 1})},
            {"structure_world_origin", LInt({-8, -64, 7})},
            {"structure", TComp({
                {"block_indices", LOfList({LInt({0}), LInt({-1})})},
                {"palette", TComp({{"default", TComp({
                    {"block_palette", nbt::Tag::FromList(nbt::Type::Compound,
                        {TComp({{"name", nbt::Tag::FromString("minecraft:stone")},
                                {"states", TComp({})}})})}})}})}})}});
        const bool ok = decode(t, out);
        check(ok, "正例: 1x1x1 最小合法结构 -> 成功", out.error);
        if (ok) {
            checkEqI(static_cast<int64_t>(out.blockEntities.size()), 0,
                     "正例: 无 block_position_data -> 方块实体表为空（而不是伪造一条）");
            checkEqS(out.BlockNameAt(-8, -64, 7), "minecraft:stone",
                     "正例: 负坐标区域取方块名");
            // background 用 -1 表示空气；BlockNameAt 走的是 foreground，故要判 baseline
            checkEqI(out.background[0], -1, "正例: background[0] == -1 原样保留");
        }
    }
}

int main()
{
    std::printf("M47 结构请求(132/133) 对照实验：真身 vs 独立参考实现\n");
    std::printf("===================================================\n");

    Test132WireFormat();
    Test133Decode();
    TestDecodeNegatives();

    std::printf("\n---------------------------------------------------\n");
    std::printf("合计：[ OK ] %d / [FAIL] %d\n", g_ok, g_fail);
    return g_fail == 0 ? 0 : 1;
}
