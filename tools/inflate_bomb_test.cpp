// ============================================================================
//  解压炸弹对照实验（M27 的证据）
// ============================================================================
//  目的：用一个**可复跑**的实验，证明「解压输出上限」真的在起作用，而不是
//        只靠读代码断言「有 _if (size >= LIMIT)_ 所以安全」。
//
//  做法：
//    1. 用真实 zlib 构造一个**极高压缩比**的输入（连续零字节的 deflate 流）。
//       16 MiB 全零 deflate 后只有几十 KiB —— 这就是炸弹的最小形态。
//    2. 直接调用工程里**真实的** ZlibCompress::DecompressInto / Decompress
//       （#include 真头文件，不复制实现），观察：
//         * 改造前：输出会一路膨胀到输入压缩比的极限；
//         * 改造后：在 kMaxDecompressedSize 处明确失败（返回 false）。
//    3. 同时验证**正常包零影响**：一个远小于上限的真实负载必须照常解出。
//
//  ⚠ 阈值一律**从 ZlibCompress::kMaxDecompressedSize 派生**，不写死字面量：
//    该常量与 ConnectInstance::HandlePacket 的 packetlength 上限是同一条契约。
//    2026-10-03 它由 1 MiB 放宽到 16 MiB（理由：StartGame / LevelChunk 等大包
//    解压后可达 2~8 MB，1 MiB 会截断半包、让持久 inflate 流停在包中间，后续包
//    全部 Z_DATA_ERROR）。当时只改了实现与两个实现的注释、**没同步本测试**，
//    导致 6 项建立在旧 1 MiB 前提上的断言误报 FAIL。派生写法保证今后再调契约
//    时本测试自动跟随，不会再出现同类不同步。
//
//  断言（每条都打印实测数字，便于人工复核）：
//    [1] 上限常量 == 16 MiB（与接收链的单包长度上限同值）
//    [2] 炸弹输入 < 64 KiB（确属「小输入」）
//    [3] 刚跨上限的炸弹（LIMIT+4096）→ 失败返回（不 OOM、不返回数据）
//    [4] 同一炸弹走「返回值版」Decompress → 返回空
//    [5] 2×LIMIT 级炸弹 → 同样失败返回
//    [6] 正常负载（200 KiB）→ 成功解出且字节完全一致
//    [7] 0xFF 透传路径不受上限影响
//    [8] 超过上限的**合法**负载（LIMIT+4096）→ 按失败处理（契约：接收链会丢弃该包）
//
//  编译运行：bash tools/inflate_bomb_test.sh
// ============================================================================

#include "Crypto/ZlibCompress.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <zlib.h>

namespace {

int g_fail = 0;

void check(bool ok, const char* label, const std::string& detail = std::string()) {
    std::printf("  %s  %-58s %s\n", ok ? "PASS" : "FAIL", label, detail.c_str());
    if (!ok) ++g_fail;
}

// 用真实 raw deflate 压一段数据（windowBits = -15，与 ZlibCompress 同口径）。
std::vector<uint8_t> rawDeflate(const std::vector<uint8_t>& in) {
    z_stream zs;
    std::memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, -15, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        return {};
    }
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    std::vector<uint8_t> buf(65536);
    std::vector<uint8_t> out;
    int ret;
    do {
        zs.next_out = buf.data();
        zs.avail_out = static_cast<uInt>(buf.size());
        ret = deflate(&zs, Z_FINISH);
        const size_t produced = buf.size() - zs.avail_out;
        out.insert(out.end(), buf.begin(), buf.begin() + produced);
    } while (ret == Z_OK);
    deflateEnd(&zs);
    if (ret != Z_STREAM_END) return {};
    return out;
}

// 造「首字节 0x00 标识 + raw deflate」的线格式（ZlibCompress::DecompressInto 的输入形态）。
std::vector<uint8_t> wireFormat(const std::vector<uint8_t>& payload, bool compressed) {
    std::vector<uint8_t> out;
    if (compressed) {
        out.push_back(0x00);
        auto body = rawDeflate(payload);
        out.insert(out.end(), body.begin(), body.end());
    } else {
        out.push_back(0xFF);   // 未压缩透传
        out.insert(out.end(), payload.begin(), payload.end());
    }
    return out;
}

// 全零负载：压缩比最高的炸弹形态。
std::vector<uint8_t> zeros(size_t n) { return std::vector<uint8_t>(n, 0); }

} // namespace

int main() {
    std::printf("=== 解压炸弹对照实验 ===\n");

    // [1] 上限常量必须与接收链的单包长度上限同值。
    //     这是契约的**镜像**（接收链的 packetlength 上限是 HandlePacket 里的局部
    //     常量，测试够不到），故这里写死 16 MiB；两边改动必须同步 —— 见文件头说明。
    const size_t LIMIT = ZlibCompress::kMaxDecompressedSize;
    check(LIMIT == 16 * 1024 * 1024, "[1] kMaxDecompressedSize == 16 MiB",
          "实测 " + std::to_string(LIMIT));

    // ---- 构造炸弹（刚跨上限的最小形态：阈值从 LIMIT 派生）----
    const size_t bombRaw = LIMIT + 4096;              // 全零 ⇒ 极高压缩比
    auto bombWire = wireFormat(zeros(bombRaw), true);
    const double ratio = bombWire.empty() ? 0.0
        : double(bombRaw) / double(bombWire.size());
    check(!bombWire.empty() && bombWire.size() < 64 * 1024,
          "[2] 炸弹输入 < 64 KiB（小输入）",
          "压缩后 " + std::to_string(bombWire.size()) + " 字节 / 原始 "
              + std::to_string(bombRaw) + " 字节，压缩比 " + std::to_string(ratio) + ":1");

    // ---- 用真实实现解压 ----
    ZlibCompress impl;
    std::vector<uint8_t> out;
    const bool okBomb = impl.DecompressInto(bombWire, out);
    check(!okBomb, "[3] LIMIT+4096 炸弹 → 失败返回（不膨胀、不 OOM）",
          std::string("DecompressInto 返回 ") + (okBomb ? "true（!!危险）" : "false")
              + "，输出缓冲 " + std::to_string(out.size()) + " 字节");

    // [4] 单次 Decompress（返回值版本）同样必须失败
    std::vector<uint8_t> out2 = impl.Decompress(bombWire);
    check(out2.empty(), "[4] Decompress（返回值版）对炸弹返回空",
          "实测 " + std::to_string(out2.size()) + " 字节");

    // [5] 更大一级的炸弹（2×LIMIT）同样必须被挡住
    auto bomb2x = wireFormat(zeros(LIMIT * 2), true);
    std::vector<uint8_t> out3;
    const bool ok2x = impl.DecompressInto(bomb2x, out3);
    check(!ok2x, "[5] 2×LIMIT 炸弹 → 失败返回",
          "输入 " + std::to_string(bomb2x.size()) + " 字节，返回 "
              + (ok2x ? "true（!!危险）" : "false"));

    // ---- 正常负载零影响 ----
    std::vector<uint8_t> normal(200 * 1024);
    for (size_t i = 0; i < normal.size(); ++i) {
        normal[i] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);   // 低压缩比的可压缩数据
    }
    auto normalWire = wireFormat(normal, true);
    std::vector<uint8_t> outN;
    const bool okN = impl.DecompressInto(normalWire, outN);
    const bool same = okN && outN.size() == normal.size() &&
                      std::memcmp(outN.data(), normal.data(), normal.size()) == 0;
    check(same, "[6] 正常负载（200 KiB）往返一致",
          "输入 " + std::to_string(normalWire.size()) + " → 输出 "
              + std::to_string(outN.size()) + " 字节，逐字节比对 "
              + (same ? "一致" : "不一致"));

    // ---- 透传路径（0xFF）不受上限影响 ----
    std::vector<uint8_t> pass(4096, 0xAB);
    auto passWire = wireFormat(pass, false);
    std::vector<uint8_t> outP;
    const bool okP = impl.DecompressInto(passWire, outP);
    check(okP && outP == pass, "[7] 0xFF 透传路径正常（不受上限影响）",
          "输出 " + std::to_string(outP.size()) + " 字节");

    // ---- 超上限的合法负载 → 按契约失败（接收链本就会丢弃） ----
    // 内容取低压缩比（伪随机字节），确保它真的是「合法大包」而非另一种炸弹。
    std::vector<uint8_t> big(LIMIT + 4096);
    for (size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<uint8_t>((i * 17 + 3) & 0xFF);
    }
    auto bigWire = wireFormat(big, true);
    std::vector<uint8_t> outB;
    const bool okB = impl.DecompressInto(bigWire, outB);
    check(!okB && outB.empty(),
          "[8] LIMIT+4096 合法负载 → 按契约失败（等价于上层丢弃该包）",
          "返回 " + std::string(okB ? "true" : "false"));

    std::printf("=== 结果：%s（FAIL=%d）===\n",
                g_fail ? "有问题" : "全部通过", g_fail);
    return g_fail ? 1 : 0;
}
