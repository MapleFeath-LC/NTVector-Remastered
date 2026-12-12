#pragma once
// PacketCompression —— 基岩版「网络设置」压缩层：Flate=0（raw DEFLATE）、
// Snappy=1（raw 块，无长度前缀）、NetEase=2（固定 Flate + 32KB dict）、None=0xffff。
// 此前只实现 0 与 2：服务端下发 0xffff 时包体未压缩却被当 raw deflate 去 inflate ⇒
// 全部丢弃（表现为连上就掉线）。现两者都是具名分支，不再静默降级。
// Snappy 为自带最小实现（本工程无 libsnappy），语义同 golang/snappy block 格式。
// ⚠ 0xffff 与 1 的包体都是裸数据、没有标识字节，绝不可交给 inflate()。

#include <vector>
#include <cstdint>
#include <algorithm>   // std::min
#include "ZlibCompress.h"

//  NoneCompress —— CompressionAlgorithm == 0xffff：完全不压缩，逐字节透传。
//  线格式：包体 == 明文包体，一字节不多一字节不少。
//  【解压上限】仍按 kMaxDecompressedSize 设防：对端（或中间人）可能谎报 None 却塞入
//  超大包体，透传前先判长度，与另外两条路径的防护口径保持一致。
class NoneCompress : public ZlibCompress {
public:
    NoneCompress() = default;
    ~NoneCompress() override = default;

    NoneCompress(const NoneCompress&) = delete;
    NoneCompress& operator=(const NoneCompress&) = delete;

    std::vector<uint8_t> Compress(const std::vector<uint8_t>& data) override {
        std::vector<uint8_t> out;
        CompressInto(data, out);
        return out;
    }
    bool CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) override {
        // 透传：不做任何变换。空输入 → 空输出。
        out = data;
        return true;
    }

    std::vector<uint8_t> Decompress(const std::vector<uint8_t>& data) override {
        std::vector<uint8_t> out;
        DecompressInto(data, out);
        return out;
    }
    bool DecompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) override {
        out.clear();
        if (data.size() > kMaxDecompressedSize) {
            LOG(LOG_NETWORK, "NoneCompress: payload exceeds limit (",
                data.size(), " > ", kMaxDecompressedSize, " bytes), dropping packet");
            return false;
        }
        out = data;
        return true;
    }
};

//  SnappyCompress —— CompressionAlgorithm == 1：golang/snappy 的 block 格式。
//  线格式（与 github.com/golang/snappy 的 Encode/Decode 逐字节兼容）：
//  ⚠ 【重要事实：MC 游戏协议实际不会下发 Snappy】
//  ⚠ 【与 FFM 的实现差异（判据往保守方向偏）】
// （完整说明见 _comment_backup 同名文件）
class SnappyCompress : public ZlibCompress {
public:
    SnappyCompress() = default;
    ~SnappyCompress() override = default;

    SnappyCompress(const SnappyCompress&) = delete;
    SnappyCompress& operator=(const SnappyCompress&) = delete;

    std::vector<uint8_t> Compress(const std::vector<uint8_t>& data) override {
        std::vector<uint8_t> out;
        CompressInto(data, out);
        return out;
    }

    bool CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) override {
        out.clear();
        WriteVarint32(out, static_cast<uint32_t>(data.size()));

        const size_t n = data.size();
        if (n == 0) {
            return true;
        }

        // 长度前缀之后是 tag 块序列。为了能对「紧邻的前一块」做跨块匹配（Snappy 的
        // offset 可以跨过块边界，只要落在已输出范围内），这里按**整段**编码，
        // 而不是像全 literal 版那样机械地 64KiB 切分。
        const uint8_t* in = data.data();
        size_t ip = 0;                 // 当前输入位置
        size_t litStart = 0;           // 待输出的 literal 起点
        const size_t kMaxOffset = 65535;

        // 哈希表：key = 4 字节哈希，value = 该位置在输入中的下标 + 1（0 表示空）
        std::vector<uint32_t> table(1u << 14, 0);
        auto hash4 = [](const uint8_t* p) -> uint32_t {
            uint32_t v = static_cast<uint32_t>(p[0]) |
                         (static_cast<uint32_t>(p[1]) << 8) |
                         (static_cast<uint32_t>(p[2]) << 16) |
                         (static_cast<uint32_t>(p[3]) << 24);
            return (v * 0x1e35a7bdu) >> 18;   // 32-14 = 18
        };

        while (ip + 4 <= n) {
            const uint32_t h = hash4(in + ip);
            const size_t cand = table[h];
            table[h] = static_cast<uint32_t>(ip + 1);

            bool matched = false;
            size_t mlen = 0;
            size_t moff = 0;
            if (cand != 0) {
                const size_t c = cand - 1;
                const size_t off = ip - c;
                if (off > 0 && off <= kMaxOffset && c < ip) {
                    // 逐字节确认（哈希可能碰撞）
                    size_t l = 0;
                    while (ip + l < n && in[c + l] == in[ip + l]) {
                        ++l;
                    }
                    if (l >= 4) {
                        matched = true;
                        mlen = l;
                        moff = off;
                    }
                }
            }

            if (!matched) {
                ++ip;
                continue;
            }

            // 先把 ip 之前的待输出 literal 冲出去
            if (ip > litStart) {
                EmitLiteral(out, in + litStart, ip - litStart);
            }

            // Snappy 的 copy 长度上限：copy1 最大 11，copy2/copy4 最大 64。
            // 超出部分拆成多个 copy（这是标准做法，解码端按多个块拼回）。
            size_t remaining = mlen;
            do {
                const size_t chunk = (std::min)(remaining, static_cast<size_t>(64));
                EmitCopy(out, moff, chunk);
                remaining -= chunk;
            } while (remaining > 0);

            ip += mlen;
            litStart = ip;
        }

        // 收尾 literal
        if (litStart < n) {
            EmitLiteral(out, in + litStart, n - litStart);
        }
        return true;
    }

    std::vector<uint8_t> Decompress(const std::vector<uint8_t>& data) override {
        std::vector<uint8_t> out;
        if (!DecompressInto(data, out)) {
            return std::vector<uint8_t>();
        }
        return out;
    }

    bool DecompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) override {
        out.clear();
        if (data.empty()) {
            return true;   // 空输入 → 空输出
        }

        size_t pos = 0;
        // ---- 1) 长度前缀：**先在分配前**判上限（对齐 FFM 的 DecodedLen 语义）----
        uint64_t decodedLen = 0;
        {
            int shift = 0;
            bool ok = false;
            while (pos < data.size() && shift <= 28) {
                const uint8_t b = data[pos++];
                decodedLen |= static_cast<uint64_t>(b & 0x7F) << shift;
                if ((b & 0x80) == 0) { ok = true; break; }
                shift += 7;
            }
            if (!ok) {
                LOG(LOG_NETWORK, "Snappy: malformed length prefix");
                return false;
            }
            if (decodedLen > kMaxDecompressedSize) {
                LOG(LOG_NETWORK, "Snappy: decoded size ", decodedLen,
                    " exceeds limit ", kMaxDecompressedSize, ", dropping packet");
                return false;
            }
        }

        out.reserve(static_cast<size_t>(decodedLen));

        // ---- 2) tag 块解码 ----
        while (pos < data.size()) {
            const uint8_t tag = data[pos++];
            const uint8_t type = tag & 0x03;

            if (type == 0x00) {                       // literal
                size_t len = tag >> 2;
                if (len >= 60) {
                    const size_t extra = len - 59;    // 60→1, 61→2, 62→3, 63→4
                    if (pos + extra > data.size()) {
                        LOG(LOG_NETWORK, "Snappy: truncated literal length");
                        out.clear();
                        return false;
                    }
                    size_t v = 0;
                    for (size_t i = 0; i < extra; ++i) {
                        v |= static_cast<size_t>(data[pos + i]) << (8 * i);
                    }
                    pos += extra;
                    len = v + 1;
                } else {
                    len += 1;
                }
                if (pos + len > data.size()) {
                    LOG(LOG_NETWORK, "Snappy: literal overruns input");
                    out.clear();
                    return false;
                }
                // 上限二次校验：长度前缀可能谎报，实际 literal 累加也不能越界。
                if (out.size() + len > kMaxDecompressedSize) {
                    LOG(LOG_NETWORK, "Snappy: output exceeds limit during literal");
                    out.clear();
                    return false;
                }
                out.insert(out.end(), data.begin() + pos, data.begin() + pos + len);
                pos += len;
                continue;
            }

            size_t len = 0;
            size_t offset = 0;
            if (type == 0x01) {                       // copy with 1-byte offset
                if (pos >= data.size()) {
                    LOG(LOG_NETWORK, "Snappy: truncated copy1");
                    out.clear();
                    return false;
                }
                len = 4 + ((tag >> 2) & 0x07);
                offset = ((static_cast<size_t>(tag) & 0xE0) << 3) | data[pos++];
            } else if (type == 0x02) {                // copy with 2-byte offset
                if (pos + 2 > data.size()) {
                    LOG(LOG_NETWORK, "Snappy: truncated copy2");
                    out.clear();
                    return false;
                }
                len = 1 + (tag >> 2);
                offset = static_cast<size_t>(data[pos]) |
                         (static_cast<size_t>(data[pos + 1]) << 8);
                pos += 2;
            } else {                                  // type == 0x03, copy with 4-byte offset
                if (pos + 4 > data.size()) {
                    LOG(LOG_NETWORK, "Snappy: truncated copy4");
                    out.clear();
                    return false;
                }
                len = 1 + (tag >> 2);
                offset = static_cast<size_t>(data[pos]) |
                         (static_cast<size_t>(data[pos + 1]) << 8) |
                         (static_cast<size_t>(data[pos + 2]) << 16) |
                         (static_cast<size_t>(data[pos + 3]) << 24);
                pos += 4;
            }

            if (offset == 0 || offset > out.size()) {
                LOG(LOG_NETWORK, "Snappy: invalid copy offset ", offset,
                    " (output so far ", out.size(), ")");
                out.clear();
                return false;
            }
            if (out.size() + len > kMaxDecompressedSize) {
                LOG(LOG_NETWORK, "Snappy: output exceeds limit during copy");
                out.clear();
                return false;
            }
            // 重叠复制是 Snappy 的常规形态（offset < len 时逐字节自产自销），必须
            // 逐字节而不是 memcpy 整段搬 —— 整段搬会在 offset < len 时读到未初始化数据。
            const size_t src = out.size() - offset;
            for (size_t i = 0; i < len; ++i) {
                out.push_back(out[src + i]);
            }
        }

        if (out.size() != decodedLen) {
            LOG(LOG_NETWORK, "Snappy: decoded size mismatch, prefix ", decodedLen,
                " actual ", out.size());
            out.clear();
            return false;
        }
        return true;
    }

private:
    static void WriteVarint32(std::vector<uint8_t>& out, uint32_t v) {
        while (v >= 0x80) {
            out.push_back(static_cast<uint8_t>(v | 0x80));
            v >>= 7;
        }
        out.push_back(static_cast<uint8_t>(v));
    }

    // literal 块：tag 低 2 位 = 00，长度 - 1 编在 tag>>2 或其后 1/2/3/4 字节。
    static void EmitLiteral(std::vector<uint8_t>& out, const uint8_t* p, size_t len) {
        if (len == 0) return;
        const size_t lm1 = len - 1;
        if (len <= 60) {
            out.push_back(static_cast<uint8_t>(lm1 << 2));
        } else if (lm1 < (1u << 8)) {
            out.push_back(static_cast<uint8_t>(60 << 2));
            out.push_back(static_cast<uint8_t>(lm1));
        } else if (lm1 < (1u << 16)) {
            out.push_back(static_cast<uint8_t>(61 << 2));
            out.push_back(static_cast<uint8_t>(lm1 & 0xFF));
            out.push_back(static_cast<uint8_t>((lm1 >> 8) & 0xFF));
        } else if (lm1 < (1u << 24)) {
            out.push_back(static_cast<uint8_t>(62 << 2));
            out.push_back(static_cast<uint8_t>(lm1 & 0xFF));
            out.push_back(static_cast<uint8_t>((lm1 >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>((lm1 >> 16) & 0xFF));
        } else {
            out.push_back(static_cast<uint8_t>(63 << 2));
            out.push_back(static_cast<uint8_t>(lm1 & 0xFF));
            out.push_back(static_cast<uint8_t>((lm1 >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>((lm1 >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((lm1 >> 24) & 0xFF));
        }
        out.insert(out.end(), p, p + len);
    }

    // copy 块：4 <= len <= 64，offset 1..65535。
    // 优先 copy1（最省字节），offset 超 8 位时退 copy2。
    static void EmitCopy(std::vector<uint8_t>& out, size_t offset, size_t len) {
        if (offset < 2048 && len >= 4 && len <= 11) {
            // copy1: tag = ((offset>>8)<<5) | ((len-4)<<2) | 01
            const uint8_t tag = static_cast<uint8_t>(((offset >> 8) << 5) |
                                                     ((len - 4) << 2) | 0x01);
            out.push_back(tag);
            out.push_back(static_cast<uint8_t>(offset & 0xFF));
        } else {
            // copy2: tag = ((len-1)<<2) | 10，随后 2 字节小端 offset
            out.push_back(static_cast<uint8_t>(((len - 1) << 2) | 0x02));
            out.push_back(static_cast<uint8_t>(offset & 0xFF));
            out.push_back(static_cast<uint8_t>((offset >> 8) & 0xFF));
        }
    }
};
