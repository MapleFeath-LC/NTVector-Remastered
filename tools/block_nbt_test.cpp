// ===========================================================================
//  M48「方块 NBT 写入器」对照实验（第 74 轮）
//
//  思路：**不手写简化复现**，而是直接编真身源文件（BlockActorData / LecternUpdate /
//  PlayerToggleCrafterSlotRequest / StructureBlockUpdate / BlockNbtBuilder + NBT 编解码），
//  再用**本文件自带的独立解码器**（Dec / NbtScan，不引用工程任何写入函数）逐字节核对。
//
//  为什么必须独立解码：如果用工程的 BinaryReader 去读工程的 BinaryWriter 产出，
//  「两边同时写错同一个字节」会互相抵消而假绿（第 72 轮 msgpack_depth_test 的教训）。
//
//  覆盖的线格式判据（每一条都对应一个真实踩过的失败模式）：
//    T1  56  BlockActorData：包头 varint / BlockPos / NBT 根名为空串 / id 在 compound 内部
//    T2  125 LecternUpdate：字段次序 page -> page_count -> position
//    T3  306 PlayerToggleCrafterSlotRequest：包头 varint 2 字节 + 坐标**定长 i32**（非 varint）
//    T4  90  StructureBlockUpdate：filtered_structure_name 存在 + 14 字段 settings 全量顺序
//    T5  BlockNbtBuilder：schema 定型（disabled_slots 必须是 TAG_Short 而不是 TAG_Int）
//    T6  BlockNbtBuilder：拒绝（异构数组 / schema 说整数却给了字符串 / JSON null）
//    T7  BuildFromJsonRaw：不注入 id、不补通用三字段（与 BuildFromJson 的边界）
//
//  退出码：0 = 全部 [ OK ]；1 = 有 [FAIL]。
// ===========================================================================
#include "NBT/NbtIo.h"           // nbt::Write / nbt::Encoding（独立解码器只用来产字节）
#include "Packets/BlockActorData.h"
#include "Packets/BlockNbtBuilder.h"
#include "Packets/LecternUpdate.h"
#include "Packets/PlayerToggleCrafterSlotRequest.h"
#include "Packets/StructureBlockUpdate.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

// ---------------------------------------------------------------- 断言
static int g_ok = 0;
static int g_fail = 0;

static void check(bool cond, const char* what, const std::string& detail = std::string())
{
    if (cond) {
        std::printf("[ OK ] %s\n", what);
        ++g_ok;
    } else {
        std::printf("[FAIL] %s%s%s\n", what, detail.empty() ? "" : "  << ", detail.c_str());
        ++g_fail;
    }
}

static std::string num(long long v)
{
    char b[32];
    std::snprintf(b, sizeof(b), "%lld", v);
    return b;
}

// ---------------------------------------------------------------- 独立解码器
struct Dec
{
    const std::vector<unsigned char>& b;
    size_t i = 0;
    bool   ok = true;

    explicit Dec(const std::vector<unsigned char>& d) : b(d) {}

    size_t left() const { return b.size() - i; }
    bool   atEnd() const { return i == b.size(); }

    bool need(size_t n)
    {
        if (i + n > b.size()) { ok = false; return false; }
        return true;
    }

    unsigned char u8()
    {
        if (!need(1)) return 0;
        return b[i++];
    }

    int32_t i32le()
    {
        if (!need(4)) return 0;
        uint32_t u = static_cast<uint32_t>(b[i]) | (static_cast<uint32_t>(b[i + 1]) << 8) |
                     (static_cast<uint32_t>(b[i + 2]) << 16) | (static_cast<uint32_t>(b[i + 3]) << 24);
        i += 4;
        return static_cast<int32_t>(u);
    }

    int64_t i64le()
    {
        uint64_t u = 0;
        for (int k = 7; k >= 0; --k) u = (u << 8) | static_cast<uint64_t>(b[i + k]);
        i += 8;
        return static_cast<int64_t>(u);
    }

    float f32le()
    {
        uint32_t u = static_cast<uint32_t>(i32le());
        float f = 0.0f;
        std::memcpy(&f, &u, sizeof(f));
        return f;
    }

    // 无符号 LEB128（最多 10 组）
    uint64_t varu()
    {
        uint64_t r = 0;
        int      shift = 0;
        for (int k = 0; k < 10; ++k) {
            if (!need(1)) return 0;
            unsigned char c = b[i++];
            r |= static_cast<uint64_t>(c & 0x7F) << shift;
            if ((c & 0x80) == 0) return r;
            shift += 7;
        }
        ok = false;
        return 0;
    }

    int32_t zig32()
    {
        uint32_t u = static_cast<uint32_t>(varu());
        return static_cast<int32_t>((u >> 1) ^ static_cast<uint32_t>(-static_cast<int32_t>(u & 1)));
    }

    int64_t zig64()
    {
        uint64_t u = varu();
        return static_cast<int64_t>((u >> 1) ^ static_cast<uint64_t>(-static_cast<int64_t>(u & 1)));
    }

    std::string str()
    {
        uint32_t n = static_cast<uint32_t>(varu());
        if (!need(n)) return std::string();
        std::string s(reinterpret_cast<const char*>(&b[i]), n);
        i += n;
        return s;
    }

    // BlockCoordinates：x zigzag32 / y varuint32 / z zigzag32
    void blockPos(int32_t& x, int32_t& y, int32_t& z)
    {
        x = zig32();
        y = static_cast<int32_t>(varu());
        z = zig32();
    }
};

// --------------------------------------------------- 独立 NBT 扫描器（只取标量）
// 产出形如 "s:CommandBlock" / "b:1" / "i:3" / "h:5" / "L:9" / "f:1.5" / "d:2.5" 的扁平表。
// 复合键用点号连接（与工程侧 NBTFields 的口径一致，便于人读）。
struct NbtScan
{
    std::map<std::string, std::string> scalar;
    std::string                        rootName;
    uint8_t                            rootType = 0xFF;
    bool                               ok       = true;

    bool value(Dec& d, uint8_t type, const std::string& key, int depth)
    {
        if (depth > 16) { ok = false; return false; }
        switch (type) {
        case 1:  scalar[key] = "b:" + num(static_cast<int8_t>(d.u8())); return true;
        case 2: {
            uint16_t v = static_cast<uint16_t>(d.u8()) | (static_cast<uint16_t>(d.u8()) << 8);
            scalar[key] = "h:" + num(static_cast<int16_t>(v));
            return true;
        }
        case 3:  scalar[key] = "i:" + num(d.zig32()); return true;
        case 4:  scalar[key] = "L:" + num(d.zig64()); return true;
        case 5:  scalar[key] = "f:" + num(static_cast<long long>(d.f32le() * 1000.0f)); return true;
        case 6: {
            int64_t raw = d.i64le();
            double  dv  = 0.0;
            std::memcpy(&dv, &raw, sizeof(dv));
            scalar[key] = "d:" + num(static_cast<long long>(dv * 1000.0));
            return true;
        }
        case 8:  scalar[key] = "s:" + d.str(); return true;
        case 9: {   // List
            uint8_t et = d.u8();
            int32_t n  = d.zig32();
            for (int32_t k = 0; k < n && d.ok; ++k) {
                value(d, et, key + "[" + num(k) + "]", depth + 1);
            }
            return true;
        }
        case 10: {  // Compound
            for (;;) {
                if (!d.need(1)) { ok = false; return false; }
                uint8_t t = d.u8();
                if (t == 0) return true;
                std::string k = d.str();
                if (!value(d, t, key.empty() ? k : key + "." + k, depth + 1)) return false;
            }
        }
        case 7: case 11: case 12: {
            int32_t n = d.zig32();
            size_t  w = (type == 7) ? 1 : (type == 11 ? 4 : 8);
            d.need(static_cast<size_t>(n < 0 ? 0 : n) * w);
            scalar[key] = "arr:" + num(n);
            return true;
        }
        default:
            ok = false;
            return false;
        }
    }

    // 解析「根 type + 根名 + 载荷」
    bool parse(Dec& d)
    {
        rootType = d.u8();
        if (rootType == 0) return true;
        rootName = d.str();
        // 方块实体 NBT 必须有**空根名**（见 BlockActorData.h 的说明）
        if (rootType != 10) { ok = false; return false; }
        return value(d, 10, "", 0);
    }
};

static const std::string* find(const NbtScan& s, const char* k)
{
    std::map<std::string, std::string>::const_iterator it = s.scalar.find(k);
    return (it == s.scalar.end()) ? nullptr : &it->second;
}

static std::string show(const NbtScan& s, const char* k)
{
    const std::string* v = find(s, k);
    return v ? *v : std::string("<missing>");
}

// ===========================================================================
//  T1  56 BlockActorData
// ===========================================================================
static void test_block_actor_data()
{
    const std::string json =
        "{\"Command\":\"say hello\",\"TickDelay\":3,\"auto\":0,\"TrackOutput\":true}";
    nbt::Tag    tag;
    std::string err;
    const bool built = blocknbt::BuildFromJson("minecraft:command_block", json, tag, err);
    check(built, "T1.0 BuildFromJson(command_block) 成功", err);
    if (!built) return;

    BlockActorData pkt;
    pkt.Position = BlockPos{10, 64, -20};
    pkt.SetNBT(tag);

    std::vector<unsigned char> out;
    std::string                serr;
    const bool                 ser = pkt.TrySerialize(out, serr);
    check(ser, "T1.1 TrySerialize 成功", serr);
    if (!ser) return;

    Dec d(out);
    check(d.varu() == 56, "T1.2 包头 = 56", num(static_cast<long long>(out.empty() ? -1 : out[0])));

    int32_t x = 0, y = 0, z = 0;
    d.blockPos(x, y, z);
    check(x == 10 && y == 64 && z == -20, "T1.3 BlockPos = (10,64,-20)",
          "得到 (" + num(x) + "," + num(y) + "," + num(z) + ")");

    NbtScan s;
    const bool parsed = s.parse(d);
    check(parsed && s.ok, "T1.4 NBT 解析成功（根为 compound）",
          "type=" + num(s.rootType));
    check(s.rootType == 10, "T1.5 根 tag 类型 = TAG_Compound(10)", num(s.rootType));
    check(s.rootName.empty(), "T1.6 **根名为空串**（上报形态要求）",
          "rootName=\"" + s.rootName + "\"");
    check(d.atEnd(), "T1.7 整包恰好消费完（无尾随字节）",
          "剩余 " + num(static_cast<long long>(d.left())) + " 字节");

    check(show(s, "id") == "s:CommandBlock", "T1.8 compound 内部 id = \"CommandBlock\"",
          show(s, "id"));
    check(show(s, "Command") == "s:say hello", "T1.9 Command 按 String 定型", show(s, "Command"));
    check(show(s, "TickDelay") == "i:3", "T1.10 TickDelay 按 schema=Int 定型（不是 Byte/Short）",
          show(s, "TickDelay"));
    check(show(s, "auto") == "b:0", "T1.11 auto 按 schema=Byte 定型", show(s, "auto"));
    check(show(s, "TrackOutput") == "b:1", "T1.12 bool -> Byte 0/1", show(s, "TrackOutput"));
    check(show(s, "isMovable") == "b:1", "T1.13 通用字段 isMovable=Byte(1)", show(s, "isMovable"));
    check(show(s, "CustomName") == "s:", "T1.14 通用字段 CustomName=String(\"\")",
          show(s, "CustomName"));
    check(show(s, "UserCustomData") == "s:", "T1.15 通用字段 UserCustomData=String(\"\")",
          show(s, "UserCustomData"));
}

// ===========================================================================
//  T2  125 LecternUpdate
// ===========================================================================
static void test_lectern()
{
    LecternUpdate pkt;
    pkt.Page      = 3;
    pkt.PageCount = 7;
    pkt.Position  = BlockPos{1, 2, 3};

    std::vector<unsigned char> out = pkt.Serializ();
    Dec                        d(out);

    check(d.varu() == 125, "T2.1 包头 = 125", num(d.ok ? 125 : -1));

    const unsigned char first  = d.u8();
    const unsigned char second = d.u8();
    int32_t             x = 0, y = 0, z = 0;
    d.blockPos(x, y, z);

    check(first == 3 && second == 7,
          "T2.2 次序 = page(3) -> page_count(7)（**不是**先位置）",
          "得到 " + num(first) + "," + num(second));
    check(x == 1 && y == 2 && z == 3, "T2.3 位置在最后",
          "得到 (" + num(x) + "," + num(y) + "," + num(z) + ")");
    check(d.atEnd(), "T2.4 整包恰好消费完");
}

// ===========================================================================
//  T3  306 PlayerToggleCrafterSlotRequest
// ===========================================================================
static void test_crafter()
{
    PlayerToggleCrafterSlotRequest pkt;
    pkt.PosX     = -5;
    pkt.PosY     = 100;
    pkt.PosZ     = 7;
    pkt.Slot     = 4;
    pkt.Disabled = true;

    std::vector<unsigned char> out = pkt.Serializ();
    Dec                        d(out);

    const uint64_t id = d.varu();
    check(id == 306, "T3.1 包头 = 306（须 2 字节 varint）", num(static_cast<long long>(id)));
    check(out.size() >= 2 && out[0] == 0xB2 && out[1] == 0x02,
          "T3.2 包头字节 = B2 02",
          out.size() >= 2 ? (num(out[0]) + " " + num(out[1])) : std::string("<短>"));

    // 定长小端 i32 —— 若写成 varint，下面的值会全错
    const int32_t dx = d.i32le();
    const int32_t dy = d.i32le();
    const int32_t dz = d.i32le();
    check(dx == -5 && dy == 100 && dz == 7, "T3.3 坐标 = **定长小端 i32**(-5,100,7)",
          "得到 (" + num(dx) + "," + num(dy) + "," + num(dz) + ")");

    const unsigned char slot = d.u8();
    const unsigned char dis  = d.u8();
    check(slot == 4, "T3.4 slot = 4", num(slot));
    check(dis == 1, "T3.5 disabled = 1", num(dis));
    check(d.atEnd(), "T3.6 整包恰好消费完（收尾字段一个不多一个不少）",
          "剩余 " + num(static_cast<long long>(d.left())) + " 字节");
}

// ===========================================================================
//  T4  90 StructureBlockUpdate
// ===========================================================================
static void test_structure_block()
{
    StructureBlockUpdate pkt;
    pkt.Position              = BlockPos{-7, 12, 33};
    pkt.StructureName         = "my:struct";
    pkt.FilteredStructureName = "my:struct";
    pkt.DataField             = "hello";
    pkt.IncludePlayers        = true;
    pkt.ShowBoundingBox       = false;
    pkt.StructureBlockType    = StructureBlockUpdate::kTypeLoad;
    pkt.RedstoneSaveMode      = StructureBlockUpdate::kRedstoneSaveDisk;
    pkt.ShouldTrigger         = true;
    pkt.Waterlogged           = true;

    StructureSettings& st = pkt.Settings;
    st.PaletteName            = "default";
    st.IgnoreEntities         = false;
    st.IgnoreBlocks           = true;
    st.AllowNonTickingChunks  = true;
    st.Size                   = BlockPos{5, 6, 7};
    st.Offset                 = BlockPos{0, -1, 0};
    st.LastEditingPlayerUniqueID = 4242424242LL;
    st.Rotation               = 2;
    st.Mirror                 = 1;
    st.AnimationMode          = 3;
    st.AnimationDuration      = 1.5f;
    st.Integrity              = 80.0f;
    st.Seed                   = 123456u;
    st.Pivot                  = Vec3{2.0f, 2.5f, 3.0f};

    std::vector<unsigned char> out = pkt.Serializ();
    Dec                        d(out);

    check(d.varu() == 90, "T4.1 包头 = 90");

    // position(UBlockPos)
    const int32_t px = d.zig32();
    const int32_t py = static_cast<int32_t>(d.varu());
    const int32_t pz = d.zig32();
    check(px == -7 && py == 12 && pz == 33, "T4.2 位置 = UBlockPos(-7,12,33) [y 为无符号 varint]",
          "得到 (" + num(px) + "," + num(py) + "," + num(pz) + ")");

    const std::string sn = d.str();
    const std::string fn = d.str();
    const std::string df = d.str();
    check(sn == "my:struct" && fn == "my:struct",
          "T4.3 structure_name 与 filtered_structure_name 都在（1.21 起后者必需）",
          "sn=\"" + sn + "\" fn=\"" + fn + "\"");
    check(df == "hello", "T4.4 data_field 紧随其后（次序 name->filtered->data）", df);

    const unsigned char ip = d.u8();
    const unsigned char bb = d.u8();
    const int32_t       ty = d.zig32();
    check(ip == 1 && bb == 0 && ty == StructureBlockUpdate::kTypeLoad,
          "T4.5 include_players / show_bounding_box / type 次序正确");

    // --- 14 字段 settings（顺序即线格式）---
    const std::string palette = d.str();
    const unsigned char ie = d.u8();
    const unsigned char ib = d.u8();
    const unsigned char nt = d.u8();
    const int32_t sx = d.zig32(); const int32_t sy = static_cast<int32_t>(d.varu());
    const int32_t sz = d.zig32();
    const int32_t ox = d.zig32(); const int32_t oy = static_cast<int32_t>(d.varu());
    const int32_t oz = d.zig32();
    const int64_t uid = d.zig64();
    const unsigned char rot = d.u8();
    const unsigned char mir = d.u8();
    const unsigned char am  = d.u8();
    const float         ad  = d.f32le();
    const float         integ = d.f32le();
    const uint32_t      seed = static_cast<uint32_t>(d.i32le());
    const float         pvx = d.f32le();
    const float         pvy = d.f32le();
    const float         pvz = d.f32le();

    check(palette == "default" && ie == 0 && ib == 1 && nt == 1,
          "T4.6 settings[1-4] palette/ignoreEntities/ignoreBlocks/allowNonTicking",
          "palette=\"" + palette + "\" ie=" + num(ie) + " ib=" + num(ib) + " nt=" + num(nt));
    check(sx == 5 && sy == 6 && sz == 7, "T4.7 settings.Size = UBlockPos(5,6,7)",
          "(" + num(sx) + "," + num(sy) + "," + num(sz) + ")");
    check(ox == 0 && oy == -1 && oz == 0, "T4.8 settings.Offset = UBlockPos(0,-1,0) [y 走无符号 ⇒ -1 编码为 1]",
          "(" + num(ox) + "," + num(oy) + "," + num(oz) + ")");
    check(uid == 4242424242LL, "T4.9 LastEditingPlayerUniqueID = zigzag64（不是 varuint64）",
          num(uid));
    check(rot == 2 && mir == 1 && am == 3, "T4.10 rotation/mirror/animationMode = u8",
          num(rot) + "/" + num(mir) + "/" + num(am));
    check(ad > 1.49f && ad < 1.51f, "T4.11 animationDuration = f32", num((long long)(ad * 1000)));
    check(integ > 79.9f && integ < 80.1f, "T4.12 integrity = f32", num((long long)(integ * 1000)));
    check(seed == 123456u, "T4.13 seed = u32 小端", num(seed));
    check(pvx == 2.0f && pvy == 2.5f && pvz == 3.0f, "T4.14 pivot = 3 × f32",
          num((long long)(pvx * 1000)) + "/" + num((long long)(pvy * 1000)) +
          "/" + num((long long)(pvz * 1000)));

    const int32_t rsm = d.zig32();
    const unsigned char trig = d.u8();
    const unsigned char wl   = d.u8();
    check(rsm == StructureBlockUpdate::kRedstoneSaveDisk && trig == 1 && wl == 1,
          "T4.15 redstone_save_mode / should_trigger / waterlogged 收尾");
    check(d.atEnd(), "T4.16 整包恰好消费完（14 字段顺序全对）",
          "剩余 " + num(static_cast<long long>(d.left())) + " 字节");
}

// ===========================================================================
//  T5  BlockNbtBuilder：schema 定型
// ===========================================================================
static void test_schema_typing()
{
    nbt::Tag    tag;
    std::string err;

    // disabled_slots 在 kCrafter[] 里是 FT::Short —— 写成 Int 会让服务端按错的位宽读
    const bool built = blocknbt::BuildFromJson(
        "minecraft:crafter", "{\"disabled_slots\":255,\"triggered\":true}", tag, err);
    check(built, "T5.0 BuildFromJson(crafter) 成功", err);
    if (!built) return;

    nbt::WriteResult wr = nbt::Write(tag, std::string{}, nbt::Encoding::NetworkLittleEndian);
    check(static_cast<bool>(wr), "T5.1 编码成功", wr.error);
    if (!wr) return;

    std::vector<unsigned char> bytes(wr.data.begin(), wr.data.end());
    Dec                        d(bytes);
    NbtScan                    s;
    s.parse(d);

    check(s.ok, "T5.2 NBT 解析成功");
    check(show(s, "disabled_slots") == "h:255",
          "T5.3 disabled_slots 定型为 **TAG_Short(2)** 而不是 TAG_Int",
          show(s, "disabled_slots"));
    check(show(s, "triggered") == "b:1", "T5.4 triggered 定型为 Byte", show(s, "triggered"));
    check(show(s, "id") == "s:Crafter", "T5.5 自动补 id = \"Crafter\"", show(s, "id"));

    // 显式标注优先于 schema
    nbt::Tag    t2;
    std::string e2;
    const bool ok2 = blocknbt::BuildFromJson(
        "minecraft:crafter", "{\"disabled_slots\":{\"__t\":\"int\",\"v\":255}}", t2, e2);
    check(ok2, "T5.6 显式 {\"__t\":\"int\"} 标注可覆盖 schema", e2);
    if (ok2) {
        nbt::WriteResult w2 = nbt::Write(t2, std::string{}, nbt::Encoding::NetworkLittleEndian);
        std::vector<unsigned char> b2(w2.data.begin(), w2.data.end());
        Dec    d2(b2);
        NbtScan s2;
        s2.parse(d2);
        check(show(s2, "disabled_slots") == "i:255",
              "T5.7 覆盖生效：disabled_slots 变 TAG_Int", show(s2, "disabled_slots"));
    }
}

// ===========================================================================
//  T6  BlockNbtBuilder：拒绝非法输入（拒绝 ≠ 静默丢字段）
// ===========================================================================
static void test_rejects()
{
    nbt::Tag    tag;
    std::string err;

    err.clear();
    const bool hetero = blocknbt::BuildFromJson(
        "minecraft:chest", "{\"Items\":[1,\"two\"]}", tag, err);
    check(!hetero && !err.empty(), "T6.1 异构数组被拒绝（NBT list 必须同质）", err);

    err.clear();
    const bool wrongType = blocknbt::BuildFromJson(
        "minecraft:crafter", "{\"disabled_slots\":\"not-a-number\"}", tag, err);
    check(!wrongType && !err.empty(), "T6.2 schema 说整数却给了字符串 -> 拒绝", err);

    err.clear();
    const bool nullv = blocknbt::BuildFromJson(
        "minecraft:crafter", "{\"disabled_slots\":null}", tag, err);
    check(!nullv && !err.empty(), "T6.3 JSON null -> 拒绝（不静默当 0）", err);

    err.clear();
    const bool badjson = blocknbt::BuildFromJson("minecraft:chest", "{not json", tag, err);
    check(!badjson && !err.empty(), "T6.4 非法 JSON -> 拒绝", err);

    err.clear();
    const bool unknown = blocknbt::BuildFromJson("minecraft:stone", "{}", tag, err);
    check(!unknown, "T6.5 无方块实体的方块（stone）-> 拒绝", err);
}

// ===========================================================================
//  T7  BuildFromJsonRaw：边界 = 不注入 id、不补通用三字段
// ===========================================================================
static void test_raw()
{
    nbt::Tag    tag;
    std::string err;
    const bool  ok = blocknbt::BuildFromJsonRaw(
        "{\"Command\":\"x\",\"TickDelay\":3}", tag, err);
    check(ok, "T7.0 BuildFromJsonRaw 成功", err);
    if (!ok) return;

    nbt::WriteResult wr = nbt::Write(tag, std::string{}, nbt::Encoding::NetworkLittleEndian);
    std::vector<unsigned char> bytes(wr.data.begin(), wr.data.end());
    Dec    d(bytes);
    NbtScan s;
    s.parse(d);

    check(find(s, "id") == nullptr, "T7.1 不注入 id（raw 路径的边界）", show(s, "id"));
    check(find(s, "isMovable") == nullptr, "T7.2 不补通用三字段 isMovable", show(s, "isMovable"));
    check(find(s, "CustomName") == nullptr, "T7.3 不补通用三字段 CustomName",
          show(s, "CustomName"));
    // raw 路径无 schema ⇒ number 一律 Int
    check(show(s, "TickDelay") == "i:3", "T7.4 无 schema 时 number 一律 Int",
          show(s, "TickDelay"));
}

int main()
{
    std::printf("=== M48 方块 NBT 写入器对照实验 ===\n");
    test_block_actor_data();
    test_lectern();
    test_crafter();
    test_structure_block();
    test_schema_typing();
    test_rejects();
    test_raw();
    std::printf("--- [ OK ] %d / [FAIL] %d ---\n", g_ok, g_fail);
    return g_fail == 0 ? 0 : 1;
}
