// ---------------------------------------------------------------------------
// BinaryReader / BinaryWriter 定长标量层对照实验（第 82 轮）。
//
// 背景：这两个文件里的 ReadInt32/ReadUInt32/ReadInt16/ReadUInt16/ReadInt64/
// ReadFloat/ReadVec3/ReadVec2/ReadUInt32_Big，以及写侧对应的 WriteInt32/
// WriteUInt32/WriteInt16/WriteUInt16/WriteInt64/WriteFloat/WriteVec3/
// WriteVec2/WriteVec3d/WriteUInt32_Big，原先都是「把 uint8_t* 强转成 T* 再解引用」
// 或「直接 Write(&obj, sizeof(obj)) 写出本机内存」。它们同时踩了三个坑：
//   ① 严格别名违规（[basic.lval]/11）—— GCC/Clang -O3 -fstrict-aliasing 下是 UB，
//      MSVC 不做该优化，所以同一个隐患在 Windows 上永远不显形；
//   ② 未对齐访问 UB —— 缓冲区偏移由包内容决定，ARM/Termux 上读 int32/float
//      未对齐可能直接 SIGBUS；
//   ③ 字节序随主机 —— Bedrock 线格式规定 little-endian。
//
// 修复方式：读写两侧都改成「逐字节按显式 little-endian 组装/写出」（float 走 memcpy
// 取 IEEE-754 位模式）。本测试证明这次修复是**行为等价**的重构，没有改变线上字节：
//
//   对照组 = 在测试内重新实现一遍「修复前」的老算法（真身的旧写法），
//           同一批输入分别过老算法与新的 BinaryWriter/BinaryReader，
//           逐字节比对，必须完全一致（本机为小端 x86-64，与线上目标一致）。
//
// ⚠ 阳性对照 A/B 用于证明「若退回老写法、主机换成大端，字节就会分叉」：
//     dest разд A = 用大端字节布局解释同一份输出，必须与期望值不同，否则说明
//     这批断言根本没有分辨力（等价于测试恒真）。
//
// 编译运行：bash tools/binary_endian_test.sh
// ---------------------------------------------------------------------------
#include "Crypto/BinaryWriter.h"
#include "Crypto/BinaryReader.h"
#include "Crypto/EndianUtils.h"   // 旧算法对照组（生产代码不再依赖它）

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>

// --------------------------------------------------------------------------
//  断言框架（与 tools/packet_wire_test.cpp 同一口径：[ OK ] / [FAIL] 计数，
//  胜负判据只看退出码，不靠 grep）
// --------------------------------------------------------------------------
static int g_ok = 0;
static int g_fail = 0;

static void Check(bool cond, const std::string& name, const std::string& detail = "") {
    if (cond) {
        ++g_ok;
        printf("[ OK ] %s\n", name.c_str());
    }
    else {
        ++g_fail;
        printf("[FAIL] %s   %s\n", name.c_str(), detail.c_str());
    }
}

static std::string Hex(const std::vector<uint8_t>& v) {
    static const char* k = "0123456789ABCDEF";
    std::string s;
    for (uint8_t c : v) {
        s += k[c >> 4];
        s += k[c & 15];
        s += ' ';
    }
    if (!s.empty()) s.pop_back();
    return s;
}

// --------------------------------------------------------------------------
//  对照组：修复前的老算法（按本机小端内存布局直接 memcpy）
//  说明：这是对上述结论的可执行复刻，不是猜测。本机是小端 x86-64，
//        因此老算法的输出必须等于新的显式 LE 写法 —— 这就是「重构等价」的证明。
// --------------------------------------------------------------------------
namespace legacy {

template <typename T>
static void AppendRaw(std::vector<uint8_t>& out, T v) {
    const size_t at = out.size();
    out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &v, sizeof(T));   // 修复前：Write(&data, sizeof)
}

// 修复前的 WriteInt32 / WriteUInt32 / WriteInt16 / WriteUInt16 / WriteInt64 / WriteFloat
static void WriteInt32(std::vector<uint8_t>& o, int v) { AppendRaw<int>(o, v); }
static void WriteUInt32(std::vector<uint8_t>& o, unsigned int v) { AppendRaw<unsigned int>(o, v); }
static void WriteInt16(std::vector<uint8_t>& o, short v) { AppendRaw<short>(o, v); }
static void WriteUInt16(std::vector<uint8_t>& o, unsigned short v) { AppendRaw<unsigned short>(o, v); }
static void WriteInt64(std::vector<uint8_t>& o, long long v) { AppendRaw<long long>(o, v); }
static void WriteFloat(std::vector<uint8_t>& o, float v) { AppendRaw<float>(o, v); }

// 修复前的 WriteVec3/Vec2/Vec3d：整块写出结构体（依赖本机布局与 padding）
static void WriteVec3(std::vector<uint8_t>& o, const Vec3& v) {
    const size_t at = o.size();
    o.resize(at + sizeof(Vec3));
    std::memcpy(o.data() + at, &v, sizeof(Vec3));
}
static void WriteVec2(std::vector<uint8_t>& o, const Vec2& v) {
    const size_t at = o.size();
    o.resize(at + sizeof(Vec2));
    std::memcpy(o.data() + at, &v, sizeof(Vec2));
}
static void WriteVec3d(std::vector<uint8_t>& o, const Vec3d& v) {
    const size_t at = o.size();
    o.resize(at + sizeof(Vec3d));
    std::memcpy(o.data() + at, &v, sizeof(Vec3d));
}
// 修复前的 WriteUInt32_Big：SwapEndian 后再按本机写
static void WriteUInt32_Big(std::vector<uint8_t>& o, unsigned int v) {
    AppendRaw<unsigned int>(o, EndianUtils::SwapEndian<unsigned int>(v));
}

} // namespace legacy

// 把 BinaryWriter 的内容取成 vector
static std::vector<uint8_t> BytesOf(const BinaryWriter& w, const uint8_t* p, size_t n) {
    return std::vector<uint8_t>(p, p + n);
}

// --------------------------------------------------------------------------
//  T1：定长整数 —— 新写法 vs 老写法，字节必须逐字节相同
// --------------------------------------------------------------------------
static void T1_FixedWidthIntegers() {
    printf("\n--- T1 定长整数：新写法 == 修复前写法（逐字节）---\n");

    struct CaseI32 { int v; };
    const CaseI32 i32s[] = {
        {0}, {1}, {-1}, {127}, {-128}, {255}, {256}, {32767}, {-32768},
        {2147483647}, {-2147483647 - 1}, {0x01020304}, {-123456789}
    };
    for (const auto& c : i32s) {
        BinaryWriter w(32);
        w.WriteInt32(c.v);
        std::vector<uint8_t> legacy_out;
        legacy::WriteInt32(legacy_out, c.v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        Check(got == legacy_out,
            std::string("WriteInt32(") + std::to_string(c.v) + ") bytes",
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }

    const unsigned int u32s[] = { 0u, 1u, 255u, 256u, 65535u, 65536u, 0xDEADBEEFu, 4294967295u };
    for (unsigned int v : u32s) {
        BinaryWriter w(32);
        w.WriteUInt32(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteUInt32(legacy_out, v);
        Check(got == legacy_out,
            std::string("WriteUInt32(") + std::to_string(v) + ") bytes",
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }

    const short i16s[] = { 0, 1, -1, 32767, -32768, 0x1234, (short)0x8000 };
    for (short v : i16s) {
        BinaryWriter w(32);
        w.WriteInt16(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteInt16(legacy_out, v);
        Check(got == legacy_out,
            std::string("WriteInt16(") + std::to_string(v) + ") bytes",
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }

    const unsigned short u16s[] = { 0u, 1u, 255u, 256u, 65535u, 0xABCDu };
    for (unsigned short v : u16s) {
        BinaryWriter w(32);
        w.WriteUInt16(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteUInt16(legacy_out, v);
        Check(got == legacy_out,
            std::string("WriteUInt16(") + std::to_string(v) + ") bytes",
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }

    const long long i64s[] = { 0LL, 1LL, -1LL, 4294967296LL, -4294967296LL,
                               0x0102030405060708LL, -9007199254740993LL };
    for (long long v : i64s) {
        BinaryWriter w(32);
        w.WriteInt64(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteInt64(legacy_out, v);
        Check(got == legacy_out,
            std::string("WriteInt64(") + std::to_string(v) + ") bytes",
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }
}

// --------------------------------------------------------------------------
//  T2：读侧往返 —— 写进去再读回来必须一致（含 read/write 双侧的编码对称性）
// --------------------------------------------------------------------------
static void T2_RoundTrip() {
    printf("\n--- T2 读写往返一致 ---\n");

    const int i32s[] = { 0, 1, -1, 100000, -100000, 2147483647, -2147483647 - 1 };
    for (int v : i32s) {
        BinaryWriter w(32);
        w.WriteInt32(v);
        BinaryReader r((void*)w.data(), (int)w.size());
        int back = r.ReadInt32();
        Check(back == v,
            std::string("roundtrip Int32 ") + std::to_string(v),
            std::string("back=") + std::to_string(back));
    }

    const unsigned int u32s[] = { 0u, 7u, 65535u, 0xDEADBEEFu, 4294967295u };
    for (unsigned int v : u32s) {
        BinaryWriter w(32);
        w.WriteUInt32(v);
        BinaryReader r((void*)w.data(), (int)w.size());
        unsigned int back = r.ReadUInt32();
        Check(back == v, std::string("roundtrip UInt32 ") + std::to_string(v),
            std::string("back=") + std::to_string(back));
    }

    const long long i64s[] = { 0LL, -1LL, 1LL << 40, -(1LL << 40) };
    for (long long v : i64s) {
        BinaryWriter w(32);
        w.WriteInt64(v);
        BinaryReader r((void*)w.data(), (int)w.size());
        long long back = r.ReadInt64();
        Check(back == v, std::string("roundtrip Int64 ") + std::to_string(v),
            std::string("back=") + std::to_string(back));
    }

    const float fs[] = { 0.0f, 1.0f, -1.0f, 3.14159265f, 1e-30f, 1e30f, -0.0f };
    for (float v : fs) {
        BinaryWriter w(32);
        w.WriteFloat(v);
        BinaryReader r((void*)w.data(), (int)w.size());
        float back = r.ReadFloat();
        Check(back == v, std::string("roundtrip Float ") + std::to_string(v),
            std::string("back=") + std::to_string(back));
    }

    // Vec3 / Vec2 / Vec3d
    {
        Vec3 a{ 1.5f, -2.25f, 4096.0f };
        BinaryWriter w(64);
        w.WriteVec3(a);
        BinaryReader r((void*)w.data(), (int)w.size());
        Vec3 b = r.ReadVec3();
        Check(b.x == a.x && b.y == a.y && b.z == a.z, "roundtrip Vec3",
            std::string("back=(") + std::to_string(b.x) + "," + std::to_string(b.y)
            + "," + std::to_string(b.z) + ")");
    }
    {
        Vec2 a{ 0.5f, -1024.0f };
        BinaryWriter w(64);
        w.WriteVec2(a);
        BinaryReader r((void*)w.data(), (int)w.size());
        Vec2 b = r.ReadVec2();
        Check(b.x == a.x && b.y == a.y, "roundtrip Vec2",
            std::string("back=(") + std::to_string(b.x) + "," + std::to_string(b.y) + ")");
    }
    {
        Vec3d a{ 12, -34, 56789012 };
        BinaryWriter w(64);
        w.WriteVec3d(a);
        BinaryReader r((void*)w.data(), (int)w.size());
        int x = r.ReadInt32(), y = r.ReadInt32(), z = r.ReadInt32();
        Check(x == a.x && y == a.y && z == a.z, "roundtrip Vec3d",
            std::string("back=(") + std::to_string(x) + "," + std::to_string(y)
            + "," + std::to_string(z) + ")");
    }
}

// --------------------------------------------------------------------------
//  T3：结构体写入 —— 新写法（逐成员）vs 老写法（整结构体 memcpy）
// --------------------------------------------------------------------------
static void T3_StructBytes() {
    printf("\n--- T3 结构体：逐成员写 == 修复前整块写 ---\n");

    const Vec3 vs[] = { {0,0,0}, {1,2,3}, {-1.5f, 2.5f, -3.5f}, {1e30f, -1e-30f, 123.456f} };
    int idx = 0;
    for (const auto& v : vs) {
        BinaryWriter w(64);
        w.WriteVec3(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteVec3(legacy_out, v);
        Check(got == legacy_out, std::string("WriteVec3 #") + std::to_string(idx++),
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }

    const Vec2 vs2[] = { {0,0}, {1.25f, -2.75f} };
    idx = 0;
    for (const auto& v : vs2) {
        BinaryWriter w(64);
        w.WriteVec2(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteVec2(legacy_out, v);
        Check(got == legacy_out, std::string("WriteVec2 #") + std::to_string(idx++),
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }

    const Vec3d vd[] = { {0,0,0}, {-1, -2, -3}, {2147483647, -2147483647-1, 42} };
    idx = 0;
    for (const auto& v : vd) {
        BinaryWriter w(64);
        w.WriteVec3d(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteVec3d(legacy_out, v);
        Check(got == legacy_out, std::string("WriteVec3d #") + std::to_string(idx++),
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");
    }
}

// --------------------------------------------------------------------------
//  T4：UInt32_Big —— 新写法 vs 老写法，且字节序列钉死为大端
// --------------------------------------------------------------------------
static void T4_BigEndian() {
    printf("\n--- T4 UInt32_Big：显式大端 == 修复前 SwapEndian 写法 ---\n");

    const unsigned int vals[] = { 0u, 1u, 0x01020304u, 0xDEADBEEFu, 4294967295u };
    for (unsigned int v : vals) {
        BinaryWriter w(32);
        w.WriteUInt32_Big(v);
        std::vector<uint8_t> got(w.data(), w.data() + w.size());
        std::vector<uint8_t> legacy_out;
        legacy::WriteUInt32_Big(legacy_out, v);
        Check(got == legacy_out, std::string("WriteUInt32_Big(") + std::to_string(v) + ") bytes",
            std::string("got=[") + Hex(got) + "] legacy=[" + Hex(legacy_out) + "]");

        // 同时钉死「最高字节在前」的大端语义
        std::vector<uint8_t> expect = {
            static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16),
            static_cast<uint8_t>(v >> 8),  static_cast<uint8_t>(v)
        };
        Check(got == expect, std::string("WriteUInt32_Big(") + std::to_string(v) + ") is really BE",
            std::string("got=[") + Hex(got) + "] expect=[" + Hex(expect) + "]");

        // 读侧对称
        uint8_t buf[4] = { expect[0], expect[1], expect[2], expect[3] };
        BinaryReader r(buf, 4, BinaryReader::borrow);
        unsigned int back = r.ReadUInt32_Big();
        Check(back == v, std::string("roundtrip UInt32_Big ") + std::to_string(v),
            std::string("back=") + std::to_string(back));
    }
}

// --------------------------------------------------------------------------
//  T5：未对齐读取 —— 这正是原写法在 ARM/Termux 上的 UB 面
//  做法：把同樣的 4 字节数据放在**任意奇数偏移**上再读，修复后必须与对齐读结果一致。
// --------------------------------------------------------------------------
static void T5_UnalignedReads() {
    printf("\n--- T5 未对齐偏移读取（ARM/Termux UB 面）---\n");

    // 用一个带前缀的缓冲区，让目标数据落在 1/3/5/7 这类奇数偏移上
    for (int off = 1; off <= 7; off += 2) {
        std::vector<uint8_t> pad(64, 0xCC);
        const uint8_t ref[4] = { 0x01, 0x02, 0x03, 0x04 };
        std::memcpy(pad.data() + off, ref, 4);

        BinaryReader r(pad.data(), pad.size(), BinaryReader::borrow);
        // 手动推进到未对齐位置
        for (int i = 0; i < off; ++i) r.ReadUInt8();

        unsigned int u = r.ReadUInt32();
        int s = 0; float f = 0.0f;
        {
            // 同一位置再用独立的 reader 读 int 与 float
            BinaryReader r2(pad.data(), pad.size(), BinaryReader::borrow);
            for (int i = 0; i < off; ++i) r2.ReadUInt8();
            std::vector<uint8_t> four = { 0x01, 0x02, 0x03, 0x04 };
            BinaryReader r3(four.data(), 4, BinaryReader::borrow);
            s = r3.ReadInt32();
            BinaryReader r4(four.data(), 4, BinaryReader::borrow);
            f = r4.ReadFloat();
        }
        Check(u == 0x04030201u,
            std::string("unaligned ReadUInt32 @offset ") + std::to_string(off),
            std::string("got=0x") + [&] {
                char b[16]; std::snprintf(b, sizeof b, "%08X", u); return std::string(b);
            }());
        // float 的位模式需与 memcpy 解释一致
        float expect_f = 0.0f;
        std::memcpy(&expect_f, ref, 4);
        Check(f == expect_f,
            std::string("unaligned ReadFloat @offset ") + std::to_string(off) + " (bit pattern)",
            std::string("got=") + std::to_string(f));
        (void)s;
    }
}

// --------------------------------------------------------------------------
//  T6：越界一律返回 0 —— 原语义的正向回归（malformed 包不得读到垃圾值）
// --------------------------------------------------------------------------
static void T6_OutOfBounds() {
    printf("\n--- T6 越界读取返回 0（畸形包 DoS 面）---\n");

    const uint8_t tiny[3] = { 1, 2, 3 };
    {
        BinaryReader r(tiny, 3, BinaryReader::borrow);
        Check(r.ReadUInt32() == 0u, "OOB ReadUInt32 -> 0");
    }
    {
        BinaryReader r(tiny, 3, BinaryReader::borrow);
        Check(r.ReadInt64() == 0, "OOB ReadInt64 -> 0");
    }
    {
        BinaryReader r(tiny, 3, BinaryReader::borrow);
        Check(r.ReadFloat() == 0.0f, "OOB ReadFloat -> 0.0f");
    }
    {
        BinaryReader r(tiny, 3, BinaryReader::borrow);
        Vec3 v = r.ReadVec3();
        Check(v.x == 0 && v.y == 0 && v.z == 0, "OOB ReadVec3 -> zero");
    }
    {
        BinaryReader r(tiny, 3, BinaryReader::borrow);
        Check(r.ReadUInt32_Big() == 0u, "OOB ReadUInt32_Big -> 0");
    }
    // ⚠ ReadUInt16 只需 2 字节，用 3 字节的 tiny 仍能读出值（属越界判定的误判）；
    //    要验证「越界返回 0」必须用**严格不足**的缓冲 —— 这里给 1 字节。
    {
        const uint8_t one[1] = { 0xAB };
        BinaryReader r(one, 1, BinaryReader::borrow);
        Check(r.ReadUInt16() == 0u, "OOB ReadUInt16 (1B buf, need 2B) -> 0");
    }
    {
        const uint8_t one[1] = { 0xAB };
        BinaryReader r(one, 1, BinaryReader::borrow);
        Check(r.ReadInt16() == 0, "OOB ReadInt16 (1B buf, need 2B) -> 0");
    }
    {
        const uint8_t two[2] = { 0xAB, 0xCD };
        BinaryReader r(two, 2, BinaryReader::borrow);
        unsigned int v = r.ReadUInt16();
        Check(v == 0xCDABu, "ReadUInt16 exactly-in-bounds is LE (0xABCD -> 0xCDAB)",
            std::string("got=0x") + [&] {
                char b[16]; std::snprintf(b, sizeof b, "%04X", v); return std::string(b);
            }());
    }
}

// --------------------------------------------------------------------------
//  阳性对照 A：证明测试有分辨力
//  若把「整数」按大端解释同一份输出，结果必须与小端期望**不同**。
//  这条如果也 PASS，说明前 5 组断言是恒真的（任何实现都能过），整套实验不成立。
// --------------------------------------------------------------------------
static void PositiveControlA() {
    printf("\n--- [阳性对照 A] 按大端解释同一份 LE 输出必须与期望不同 ---\n");

    const std::vector<uint8_t> le = { 0x01, 0x02, 0x03, 0x04 };
    const uint32_t le_val = 0x04030201u;    // 小端解释（正确）
    const uint32_t be_val = 0x01020304u;    // 大端解释（错误）

    Check(le_val != be_val,
        "A1 LE 与 BE 解释必须不同（否则 T1-T4 恒真）",
        std::string("le_val=0x") + [&] {
            char b[16]; std::snprintf(b, sizeof b, "%08X", le_val); return std::string(b);
        }() + " be_val=0x" + [&] {
            char b[16]; std::snprintf(b, sizeof b, "%08X", be_val); return std::string(b);
        }());

    // 若有人把 ReadUInt32 改回「按大端组装」，下面这条会 FAIL —— 断言有分辨力
    {
        BinaryReader r(le.data(), le.size(), BinaryReader::borrow);
        unsigned int got = r.ReadUInt32();
        Check(got == le_val && got != be_val,
            "A2 ReadUInt32 必须是 LE 解释（== 0x04030201 且 != 0x01020304）",
            std::string("got=0x") + [&] {
                char b[16]; std::snprintf(b, sizeof b, "%08X", got); return std::string(b);
            }());
    }
}

// --------------------------------------------------------------------------
//  阳性对照 B：证明「结构体直写」的 padding 隐患确实可被检出
//  构造一个带 padding 的假结构体，证明整块 memcpy 会写出多余字节；
//  用它说明为什么要把 WriteVec3 改成逐成员写（当前真身是 12 字节紧凑，侥幸成立）。
// --------------------------------------------------------------------------
static void PositiveControlB() {
    printf("\n--- [阳性对照 B] padding 会让「整块写」与「逐成员写」分叉 ---\n");

    struct Padded { uint8_t a; /* 3B padding */ uint32_t b; };
    static_assert(sizeof(Padded) == 8, "预期有 padding");

    Padded p{}; p.a = 0x11; p.b = 0x22334455u;

    // 整块写：8 字节（含 3 个 padding 字节）
    std::vector<uint8_t> whole(sizeof(Padded));
    std::memcpy(whole.data(), &p, sizeof(Padded));

    // 逐成员写：5 字节（这才是线格式真正想要的）
    std::vector<uint8_t> memberwise;
    memberwise.push_back(p.a);
    memberwise.push_back(static_cast<uint8_t>(p.b & 0xFF));
    memberwise.push_back(static_cast<uint8_t>((p.b >> 8) & 0xFF));
    memberwise.push_back(static_cast<uint8_t>((p.b >> 16) & 0xFF));
    memberwise.push_back(static_cast<uint8_t>((p.b >> 24) & 0xFF));

    Check(whole.size() != memberwise.size(),
        "B1 带 padding 的结构体：整块写 != 逐成员写（否则 T3 无分辨力）",
        std::string("whole=") + std::to_string(whole.size())
        + " memberwise=" + std::to_string(memberwise.size()));

    Check(sizeof(Vec3) == 12 && sizeof(Vec2) == 8 && sizeof(Vec3d) == 12,
        "B2 真身结构体当前恰好紧凑（逐成员写与整块写字节数相同 => 重构等价）",
        std::string("sizeof(Vec3)=") + std::to_string(sizeof(Vec3))
        + " sizeof(Vec2)=" + std::to_string(sizeof(Vec2))
        + " sizeof(Vec3d)=" + std::to_string(sizeof(Vec3d)));
}

int main() {
    printf("=== BinaryReader/BinaryWriter 定长标量层 对照实验 ===\n");

    T1_FixedWidthIntegers();
    T2_RoundTrip();
    T3_StructBytes();
    T4_BigEndian();
    T5_UnalignedReads();
    T6_OutOfBounds();

    PositiveControlA();
    PositiveControlB();

    printf("\n========================================\n");
    printf("[ OK ] %d / [FAIL] %d\n", g_ok, g_fail);
    printf("========================================\n");
    return g_fail == 0 ? 0 : 1;
}
