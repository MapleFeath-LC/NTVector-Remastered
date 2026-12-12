// SubChunkCodec（TranslateChunkNBT 的落点）对照实验。
//
// 目的：
//   ① 证明 Decode -> Encode 对合法载荷**逐字节闭合**（这是 TranslateChunkNBT 的语义基础）；
//   ② 逐层覆盖 bitsPerIndex ∈ {0,1,2,4,8,16,32} 与多层/零层组合；
//   ③ 证明畸形/截断输入被判失败（而不是产生错误结构）；
//   ④ 反例：改动输入 1 字节后 round-trip 必须**不**相等 —— 证明测试不是恒真；
//   ⑤ 覆盖缓存键的负数取整边界（FloorDiv16）。
//
// 编译运行（本机 g++ 13.2.0，MinGW）：
//   "/d/sbp/c/bin/g++" -std=c++20 -I application tools/subchunk_codec_test.cpp \
//       -o /tmp/subchunk_codec_test.exe && /tmp/subchunk_codec_test.exe
#include "SubChunkCodec.h"
#include <cstdio>
#include <cstring>
#include <vector>

static int g_fail = 0;
static void check(bool ok, const char* what) {
    printf("  [%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) g_fail++;
}

// ---------------- 独立参考编码器（不调用被测代码） ----------------
// 位宽公式按「4096 个索引、每 u32 装 per 个」独立实现一遍：
// 若它与被测的 WordsForBits 不一致，round-trip 的长度就会对不上而被检出。
static size_t words_for(int bits) {
    const int per = 32 / bits;
    return (4096 + static_cast<size_t>(per) - 1) / static_cast<size_t>(per);
}

static void put_varuint(std::vector<uint8_t>& v, uint64_t x) {
    while (true) {
        const uint8_t b = static_cast<uint8_t>(x & 0x7F);
        x >>= 7;
        if (x) v.push_back(static_cast<uint8_t>(b | 0x80));
        else { v.push_back(b); break; }
    }
}
static void put_zigzag32(std::vector<uint8_t>& v, int32_t x) {
    put_varuint(v, static_cast<uint64_t>(static_cast<uint32_t>((x << 1) ^ (x >> 31))));
}

// 一层：bits==0 -> 单值；否则 indices(words_for(bits) 个 u32le) + palette
static void put_layer(std::vector<uint8_t>& w, uint8_t bits, uint32_t seed,
                      const std::vector<int32_t>& palette, int32_t single = 0) {
    w.push_back(static_cast<uint8_t>(bits << 1));
    if (bits == 0) { put_zigzag32(w, single); return; }
    const size_t words = words_for(bits);
    for (size_t i = 0; i < words; i++) {
        const uint8_t b[4] = {
            static_cast<uint8_t>(seed + i), static_cast<uint8_t>(seed + i * 3),
            static_cast<uint8_t>(seed + i * 7), static_cast<uint8_t>(seed + i * 11) };
        w.insert(w.end(), b, b + 4);
    }
    put_zigzag32(w, static_cast<int32_t>(palette.size()));
    for (int32_t p : palette) put_zigzag32(w, p);
}

static std::vector<uint8_t> make_chunk(uint8_t version, int8_t index, uint8_t storage_count) {
    std::vector<uint8_t> w;
    w.push_back(version);
    w.push_back(storage_count);
    w.push_back(static_cast<uint8_t>(index));
    return w;
}

static bool roundtrip_equal(const std::vector<uint8_t>& in) {
    SubChunkCodec::Chunk c;
    if (!SubChunkCodec::Decode(in.data(), in.size(), c)) return false;
    std::vector<uint8_t> out;
    SubChunkCodec::Encode(c, out);
    return out == in;
}

int main() {
    // ================= 1. 单值层（bits == 0）=================
    printf("-- 结构：单值层 --\n");
    {
        auto w = make_chunk(9, 4, 1);
        put_layer(w, 0, 0, {}, 42);          // 整层 runtimeID = 42
        check(roundtrip_equal(w), "bits=0 单层：Decode -> Encode 逐字节闭合");

        SubChunkCodec::Chunk c;
        const bool ok = SubChunkCodec::Decode(w.data(), w.size(), c);
        check(ok && c.layers.size() == 1 && c.layers[0].bits == 0 && c.layers[0].single == 42,
              "bits=0 单层：单值解析正确");
    }
    {
        auto w = make_chunk(9, -20, 1);      // 负的 y_index（世界 y 可以为负）
        put_layer(w, 0, 0, {}, -7);
        SubChunkCodec::Chunk c;
        const bool ok = SubChunkCodec::Decode(w.data(), w.size(), c);
        check(ok && c.index == -20 && c.layers[0].single == -7 && roundtrip_equal(w),
              "负 y_index 与负单值：解析并闭合");
    }

    // ================= 2. 各档位宽 =================
    printf("-- 结构：1/2/4/8/16/32 位索引 --\n");
    {
        const uint8_t widths[] = { 1, 2, 4, 8, 16, 32 };
        bool all_ok = true;
        for (uint8_t bits : widths) {
            auto w = make_chunk(9, 3, 1);
            put_layer(w, bits, static_cast<uint32_t>(bits * 13), { 5, -9, 100 });
            if (!roundtrip_equal(w)) { all_ok = false; printf("      (bits=%u 未闭合)\n", bits); }
        }
        check(all_ok, "1/2/4/8/16/32 六档位宽全部闭合（含 32 位：per_word=1，words=4096）");
    }

    // ================= 3. 多层 + 块实体尾部 =================
    printf("-- 结构：多层 + 尾部块实体 --\n");
    {
        auto w = make_chunk(9, -4, 3);
        put_layer(w, 0,  0, {}, 0);                       // 第 1 层全空气
        put_layer(w, 2, 17, { 1, 2, 3 });
        put_layer(w, 8, 91, { 8, -6 });
        // 尾部块实体：任意字节（本实现原样保留，不解释）
        const uint8_t nbt[] = { 0x0a, 0x00, 0x00, 0x03, 0x01, 0x02, 0x03, 0x00 };
        w.insert(w.end(), nbt, nbt + sizeof(nbt));

        SubChunkCodec::Chunk c;
        const bool ok = SubChunkCodec::Decode(w.data(), w.size(), c);
        check(ok && c.layers.size() == 3 && c.blockEntities.size() == sizeof(nbt),
              "3 层 + 8 字节块实体：层数与尾部长度解析正确");
        check(roundtrip_equal(w), "3 层 + 块实体：Decode -> Encode 逐字节闭合");
    }
    {
        auto w = make_chunk(9, 0, 0);        // 零层（全空子区块）
        check(w.size() == 3 && roundtrip_equal(w), "零层（空子区块）：3 字节头闭合");
    }

    // ================= 4. 畸形 / 截断 =================
    printf("-- 畸形与截断 --\n");
    {
        SubChunkCodec::Chunk c;
        std::vector<uint8_t> empty;
        check(!SubChunkCodec::Decode(empty.data(), 0, c), "空载荷判失败");

        auto w = make_chunk(9, 1, 1);
        check(!SubChunkCodec::Decode(w.data(), w.size(), c), "只有头、没有层数据判失败");

        auto bad_ver = make_chunk(8, 1, 1);   // v8 不支持
        put_layer(bad_ver, 0, 0, {}, 1);
        check(!SubChunkCodec::Decode(bad_ver.data(), bad_ver.size(), c), "非 v9 版本判失败");

        auto trunc_head = make_chunk(9, 1, 1);
        check(!SubChunkCodec::Decode(trunc_head.data(), 2, c), "头部只剩 2 字节判失败");
    }
    {
        // palette 声明 5 项但只给 2 项
        std::vector<uint8_t> w = make_chunk(9, 1, 1);
        w.push_back(static_cast<uint8_t>(4 << 1));       // bits = 4
        for (size_t i = 0; i < words_for(4); i++) { w.push_back(0); w.push_back(0); w.push_back(0); w.push_back(0); }
        put_zigzag32(w, 5);                              // paletteCount = 5
        put_zigzag32(w, 1); put_zigzag32(w, 2);          // 只给 2 项
        SubChunkCodec::Chunk c;
        check(!SubChunkCodec::Decode(w.data(), w.size(), c), "palette 条目数不足判失败");
    }
    {
        // paletteCount 超大（畸形）
        std::vector<uint8_t> w = make_chunk(9, 1, 1);
        w.push_back(static_cast<uint8_t>(4 << 1));
        for (size_t i = 0; i < words_for(4); i++) { w.push_back(0); w.push_back(0); w.push_back(0); w.push_back(0); }
        put_zigzag32(w, 200000);                         // > kMaxPaletteCount
        SubChunkCodec::Chunk c;
        check(!SubChunkCodec::Decode(w.data(), w.size(), c), "paletteCount 超上限判失败");
    }
    {
        // storageCount 超大
        auto w = make_chunk(9, 1, 200);
        SubChunkCodec::Chunk c;
        check(!SubChunkCodec::Decode(w.data(), w.size(), c), "storageCount 超上限判失败");
    }

    // ================= 5. 反例（防恒真）=================
    printf("-- 反例：测试不是恒真 --\n");
    {
        auto w = make_chunk(9, 6, 1);
        put_layer(w, 4, 33, { 7, -7, 123 });
        check(roundtrip_equal(w), "基准载荷闭合");

        auto tampered = w;
        tampered[w.size() - 1] ^= 0xFF;                 // 改最后一个 palette 字节
        check(!roundtrip_equal(tampered),
              "改 1 字节后 round-trip 必须不相等（否则测试恒真、不能证明任何事）");
    }

    // ================= 6. 缓存键的负数取整 =================
    printf("-- 缓存键：FloorDiv16 负数边界 --\n");
    {
        struct Case { int in; int want; };
        const Case cases[] = {
            {    0,  0 }, {   15,  0 }, {   16,  1 }, {   -1, -1 },
            {  -16, -1 }, {  -17, -2 }, { -32, -2 }, {  -33, -3 },
        };
        bool all_ok = true;
        for (const auto& c : cases) {
            if (SubChunkClient::FloorDiv16(c.in) != c.want) {
                all_ok = false;
                printf("      (FloorDiv16(%d) = %d, 期望 %d)\n",
                       c.in, SubChunkClient::FloorDiv16(c.in), c.want);
            }
        }
        check(all_ok, "8 组边界（含 -1/-16/-17）全部为向下取整");
        check(SubChunkClient::FloorDiv16(-1) != -1 / 16,
              "反例：FloorDiv16(-1) == -1，而 C++ 截断除 -1/16 == 0 —— 二者必须不同");
    }

    printf("\n%s  失败 %d 条\n", g_fail ? "FAILED" : "PASSED", g_fail);
    return g_fail ? 1 : 0;
}
