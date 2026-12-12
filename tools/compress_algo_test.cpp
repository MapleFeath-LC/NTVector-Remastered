// ============================================================================
//  Snappy / None 压缩算法对照实验（M6 的证据）
// ============================================================================
//  目的：用一个**可复跑**的实验，证明第 64 轮补的两条压缩分支真的可用，
//        而不是只靠读代码断言「我写了 class 所以应该没问题」。
//
//  做法：直接调用工程里**真实的** SnappyCompress / NoneCompress
//        （#include 真头文件，不复制实现），做往返与边界验证。
//
//  断言：
//    [None]
//      [1] 往返一致（随机负载）
//      [2] 空输入 → 空输出
//      [3] 超上限负载（> kMaxDecompressedSize）→ 解压侧拒绝
//          ⚠ 阈值从契约常量派生，不写死。该上限 2026-10-03 由 1 MiB 放宽到
//            16 MiB（大包解压后可达数 MB，1 MiB 会截断并损坏持久 inflate 流）。
//    [Snappy]
//      [4] 往返一致：随机负载（不可压缩）
//      [5] 往返一致：高重复负载（可压缩，且必须真的变小）
//      [6] 高重复负载的压缩率 < 0.5（证明 LZ77 匹配器在工作，不是全 literal）
//      [7] 往返一致：空输入
//      [8] 往返一致：多档长度（1..数百字节，覆盖 literal 长度编码的各档）
//      [9] 往返一致：跨 64 字节 copy 上限的长匹配（>64 字节重复段）
//      [10] 与**独立实现的参考解码器**逐字节一致（防自产自销：用另一段
//           独立写的解码逻辑校验，而不是复用被测类的 Decompress）
//      [11] 长度前缀谎报（超上限）→ 拒绝
//      [12] 截断流（丢掉尾巴）→ 拒绝，不崩
//      [13] 非法 offset（0）→ 拒绝
//
//  编译运行：bash tools/compress_algo_test.sh
// ============================================================================

#include "Crypto/PacketCompression.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_fail = 0;

void check(bool ok, const char* label, const std::string& detail = std::string()) {
    std::printf("  %s  %-56s %s\n", ok ? "PASS" : "FAIL", label, detail.c_str());
    if (!ok) ++g_fail;
}

std::string hex(const std::vector<uint8_t>& v, size_t limit = 24) {
    std::string s;
    char buf[8];
    for (size_t i = 0; i < v.size() && i < limit; ++i) {
        std::snprintf(buf, sizeof(buf), "%02x", v[i]);
        s += buf;
    }
    if (v.size() > limit) s += "...";
    return s;
}

// ---- 独立参考解码器：**不复用被测类**，按 Snappy 规范另写一遍 ----------------
// 目的：防「自产自销」——如果编码器与解码器有同一处误解，往返测试会双双通过。
// 这里用一份独立逻辑解回来，与原文比对。
bool refSnappyDecode(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    out.clear();
    size_t pos = 0;
    uint64_t decoded = 0;
    int shift = 0;
    bool ok = false;
    while (pos < in.size() && shift <= 28) {
        uint8_t b = in[pos++];
        decoded |= static_cast<uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80)) { ok = true; break; }
        shift += 7;
    }
    if (!ok) return false;
    if (decoded > (1u << 20)) return false;   // 参考实现同样设上限

    while (pos < in.size()) {
        uint8_t tag = in[pos++];
        uint8_t t = tag & 3;
        if (t == 0) {
            size_t len = tag >> 2;
            if (len >= 60) {
                size_t extra = len - 59;
                if (pos + extra > in.size()) return false;
                size_t v = 0;
                for (size_t i = 0; i < extra; ++i) v |= static_cast<size_t>(in[pos + i]) << (8 * i);
                pos += extra;
                len = v + 1;
            } else {
                len += 1;
            }
            if (pos + len > in.size()) return false;
            out.insert(out.end(), in.begin() + pos, in.begin() + pos + len);
            pos += len;
        } else {
            size_t len, off;
            if (t == 1) {
                if (pos >= in.size()) return false;
                len = 4 + ((tag >> 2) & 7);
                off = ((static_cast<size_t>(tag) & 0xE0) << 3) | in[pos++];
            } else if (t == 2) {
                if (pos + 2 > in.size()) return false;
                len = 1 + (tag >> 2);
                off = in[pos] | (static_cast<size_t>(in[pos + 1]) << 8);
                pos += 2;
            } else {
                if (pos + 4 > in.size()) return false;
                len = 1 + (tag >> 2);
                off = in[pos] | (static_cast<size_t>(in[pos + 1]) << 8) |
                      (static_cast<size_t>(in[pos + 2]) << 16) |
                      (static_cast<size_t>(in[pos + 3]) << 24);
                pos += 4;
            }
            if (off == 0 || off > out.size()) return false;
            size_t src = out.size() - off;
            for (size_t i = 0; i < len; ++i) out.push_back(out[src + i]);
        }
    }
    return out.size() == decoded;
}

// ---- 伪随机负载（确定性，便于复现）----
std::vector<uint8_t> makeRandom(size_t n, uint32_t seed = 12345u) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1664525u + 1013904223u;
        v[i] = static_cast<uint8_t>(x >> 24);
    }
    return v;
}

// ---- 高重复负载（LZ77 应当找到大量匹配）----
std::vector<uint8_t> makeRepetitive(size_t n) {
    std::vector<uint8_t> v(n);
    const char* pat = "MinecraftBedrock";
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(pat[i % 16]);
    return v;
}

void testNone() {
    std::printf("\n[None 0xffff]\n");
    NoneCompress nc;
    std::vector<uint8_t> data = makeRandom(4096, 777);

    bool ok = nc.CompressInto(data, data) || true;
    (void)ok;

    std::vector<uint8_t> packed;
    nc.CompressInto(data, packed);
    check(packed == data, "[1] None 往返一致（透传）",
          "in=" + std::to_string(data.size()) + " out=" + std::to_string(packed.size()));

    std::vector<uint8_t> empty, packedE;
    nc.CompressInto(empty, packedE);
    check(packedE.empty(), "[2] None 空输入 -> 空输出");

    // 阈值从契约常量派生（2026-10-03 该上限由 1 MiB 放宽到 16 MiB，
    // 本行曾写死 1024*1024+1 ⇒ 误报 FAIL；派生写法今后自动跟随）。
    // None 属 0xFF 透传：上限在 PacketCompression::DecompressInto 里按 data.size() 判。
    std::vector<uint8_t> huge(ZlibCompress::kMaxDecompressedSize + 1, 0xAB), ph, uh;
    nc.CompressInto(huge, ph);
    bool rejected = !nc.DecompressInto(ph, uh);
    check(rejected, "[3] None 超上限负载 -> 解压侧拒绝",
          "size=" + std::to_string(ph.size()) + " / limit="
              + std::to_string(ZlibCompress::kMaxDecompressedSize));
}

void testSnappy() {
    std::printf("\n[Snappy 1]\n");
    SnappyCompress sc;

    // [4] 随机负载往返
    {
        auto data = makeRandom(8192, 999);
        std::vector<uint8_t> packed, back;
        sc.CompressInto(data, packed);
        bool okd = sc.DecompressInto(packed, back);
        check(okd && back == data, "[4] Snappy 往返一致（随机负载）",
              "in=" + std::to_string(data.size()) + " packed=" + std::to_string(packed.size()));
    }

    // [5] 高重复负载往返
    {
        auto data = makeRepetitive(16384);
        std::vector<uint8_t> packed, back;
        sc.CompressInto(data, packed);
        bool okd = sc.DecompressInto(packed, back);
        check(okd && back == data, "[5] Snappy 往返一致（高重复负载）",
              "in=" + std::to_string(data.size()) + " packed=" + std::to_string(packed.size()));
    }

    // [6] 压缩率 < 0.5（证明 LZ77 真在工作）
    {
        auto data = makeRepetitive(16384);
        std::vector<uint8_t> packed;
        sc.CompressInto(data, packed);
        double ratio = static_cast<double>(packed.size()) / static_cast<double>(data.size());
        char buf[64];
        std::snprintf(buf, sizeof(buf), "ratio=%.4f (必须 <0.5)", ratio);
        check(ratio < 0.5, "[6] Snappy 压缩率证明 LZ77 匹配器在工作", buf);
    }

    // [7] 空输入
    {
        std::vector<uint8_t> empty, packed, back;
        sc.CompressInto(empty, packed);
        bool okd = sc.DecompressInto(packed, back);
        check(okd && back.empty(), "[7] Snappy 空输入 -> 空输出");
    }

    // [8] 多档长度（覆盖 literal 长度编码各档：<=60 / <256 / <65536）
    {
        bool all = true;
        std::string detail;
        const size_t lens[] = {1, 2, 4, 59, 60, 61, 255, 256, 257, 1000, 65535, 65536};
        for (size_t L : lens) {
            auto data = makeRandom(L, static_cast<uint32_t>(L * 7 + 1));
            std::vector<uint8_t> packed, back;
            sc.CompressInto(data, packed);
            if (!sc.DecompressInto(packed, back) || back != data) {
                all = false;
                detail = "fail@len=" + std::to_string(L);
                break;
            }
        }
        check(all, "[8] Snappy 各档长度往返一致", detail.empty() ? "12 档全通过" : detail);
    }

    // [9] 跨 64 字节 copy 上限的长匹配
    {
        std::vector<uint8_t> data;
        for (int i = 0; i < 8; ++i) data.push_back(static_cast<uint8_t>('A' + i));
        std::vector<uint8_t> big(4096, 'Z');            // 4096 字节同一字节 -> 需拆多个 copy
        data.insert(data.end(), big.begin(), big.end());
        std::vector<uint8_t> packed, back;
        sc.CompressInto(data, packed);
        bool okd = sc.DecompressInto(packed, back);
        char buf[80];
        std::snprintf(buf, sizeof(buf), "in=%zu packed=%zu", data.size(), packed.size());
        check(okd && back == data, "[9] Snappy 长匹配（>64 字节重复段）往返一致", buf);
    }

    // [10] 独立参考解码器交叉验证
    {
        bool all = true;
        std::string detail;
        const size_t lens[] = {0, 1, 100, 3000, 65536};
        for (size_t L : lens) {
            auto data = (L % 2 == 0) ? makeRandom(L, 42) : makeRepetitive(L);
            std::vector<uint8_t> packed, back;
            sc.CompressInto(data, packed);
            if (!refSnappyDecode(packed, back) || back != data) {
                all = false;
                detail = "mismatch@len=" + std::to_string(L) + " packed=" + hex(packed);
                break;
            }
        }
        check(all, "[10] 独立参考解码器交叉验证（防自产自销）",
              detail.empty() ? "5 档全通过" : detail);
    }

    // [11] 长度前缀谎报（超上限）→ 拒绝
    {
        std::vector<uint8_t> bad;
        // varint 2 MiB = 0x200000 -> 0x80,0x80,0x80,0x01
        bad.push_back(0x80); bad.push_back(0x80); bad.push_back(0x80); bad.push_back(0x01);
        bad.push_back(0x00);   // 一个空 literal
        std::vector<uint8_t> out;
        check(!sc.DecompressInto(bad, out), "[11] Snappy 长度前缀谎报(2MiB) -> 拒绝");
    }

    // [12] 截断流 → 拒绝
    {
        auto data = makeRepetitive(1024);
        std::vector<uint8_t> packed, back;
        sc.CompressInto(data, packed);
        packed.resize(packed.size() / 2);   // 砍掉一半
        check(!sc.DecompressInto(packed, back) || back != data,
              "[12] Snappy 截断流 -> 拒绝或不等于原文");
    }

    // [13] 非法 offset（0）→ 拒绝
    {
        std::vector<uint8_t> bad;
        bad.push_back(0x02);            // length prefix = 2
        bad.push_back(0x01 << 2);       // copy2 tag? 这里用 type=2
        // 重写为合法 tag：type=2, len=1 -> tag = (0<<2)|2 = 0x02，offset=0
        bad.clear();
        bad.push_back(0x02);            // decoded len = 2
        bad.push_back(0x02);            // tag: type=2, len=1+0=1
        bad.push_back(0x00); bad.push_back(0x00);  // offset = 0（非法）
        std::vector<uint8_t> out;
        check(!sc.DecompressInto(bad, out), "[13] Snappy 非法 offset(0) -> 拒绝");
    }
}

}  // namespace

int main() {
    std::printf("================================================================\n");
    std::printf("压缩算法对照实验（M6：None 0xffff / Snappy 1）\n");
    std::printf("================================================================\n");

    testNone();
    testSnappy();

    std::printf("\n----------------------------------------------------------------\n");
    std::printf("FAIL=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
