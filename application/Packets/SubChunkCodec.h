// 子区块载荷的**解码 / 重编码**（纯函数，无副作用、无 NeoLib 依赖）。
//
// 契约来源：NexusEgo-Thanks-Year114 modules/Conbit/Conbit
//   c_api/main.go:728            TranslateChunkNBT（主流程：SubChunkDecode -> 重新编码）
//   modules/area_request/nemc_subchunk_decode.go
//                                SubChunkBlockDecode / decodePalettedStorage / decodePalette
//   c_api/main.go:813            encodePalettedStorage（输出侧）
// ⚠ 与外部实现的一处**刻意不同**：NexusEgo 的 encodePalettedStorage 在
// （完整设计说明见 _comment_backup 下同名文件）
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include "SubChunkClient.h"   // SubChunkClient::Reader（小端 + varint + 边界原语）

namespace SubChunkCodec {

// 旧版（v8 及以下）没有 y_index 字节；本工程链路只处理 v9（SubChunkRequest 响应口径）。
constexpr uint8_t kSupportedVersion = 9;

// 畸形包防护上限：正常子区块 1~4 层、palette 至多数百项。
constexpr uint8_t  kMaxLayers        = 32;
constexpr uint64_t kMaxPaletteCount  = 100000;

struct Layer {
    uint8_t bits = 0;                  // bitsPerIndex（0 = 单值层）
    std::vector<uint32_t> indices;     // 位打包的 u32 字（bits != 0 时有效，原样保留）
    std::vector<int32_t>  palette;     // zigzag 解码后的 palette 值（bits != 0 时按 varint 数读）
    int32_t single = 0;                // bits == 0 时的整层单值
};

struct Chunk {
    uint8_t version = kSupportedVersion;
    int8_t  index   = 0;               // 子区块 Y 值
    std::vector<Layer> layers;
    std::vector<uint8_t> blockEntities;  // 层之后的全部字节（网络 NBT 块实体串），原样保留
};

// 一个位宽为 bits 的层占用多少个 u32 字。与 SubChunkClient::ParseSubchunk 用同一公式，
// 保证「解析跳过多少字节」与「编码写出多少字节」严格一致（否则 round-trip 会错位）。
inline size_t WordsForBits(int bits) {
    if (bits <= 0 || bits > 32) return 0;
    const int per_word = 32 / bits;
    return (4096 + static_cast<size_t>(per_word) - 1) / static_cast<size_t>(per_word);
}

// 解码。失败返回 false（out 内容未定义）—— 载荷来自服务端，属不可信输入。
inline bool Decode(const uint8_t* p, size_t n, Chunk& out) {
    if (!p || n < 3) return false;
    SubChunkClient::Reader r(p, n);

    out.version = r.u8();
    if (out.version != kSupportedVersion) return false;   // 只处理 v9（与解析链路同口径）
    const uint8_t storageCount = r.u8();
    if (storageCount > kMaxLayers) return false;
    out.index = static_cast<int8_t>(r.u8());

    out.layers.clear();
    out.layers.reserve(storageCount);

    for (uint8_t l = 0; l < storageCount; l++) {
        if (!r.avail(1)) return false;
        Layer lay;
        const uint8_t pt = r.u8();
        lay.bits = static_cast<uint8_t>(pt >> 1);

        if (lay.bits == 0) {
            // 整层同一方块：zigzag varint 单值（用 varint_checked：截断包返回 false，
            // 而不是被当成「单值 = 0」的合法层收下）
            uint64_t raw = 0;
            if (!r.varint_checked(raw)) return false;
            lay.single = static_cast<int32_t>(SubChunkClient::zigzagv(raw));
        } else {
            const size_t words = WordsForBits(lay.bits);
            if (words == 0 || !r.avail(words * 4)) return false;   // bits>32 时 words==0
            lay.indices.resize(words);
            std::memcpy(lay.indices.data(), r.p + r.off, words * 4);
            r.skip(words * 4);

            uint64_t praw = 0;
            if (!r.varint_checked(praw)) return false;
            const uint64_t psz = static_cast<uint64_t>(SubChunkClient::zigzagv(praw));
            if (psz > kMaxPaletteCount) return false;
            lay.palette.reserve(static_cast<size_t>(psz));
            for (uint64_t i = 0; i < psz; i++) {
                uint64_t v = 0;
                if (!r.varint_checked(v)) return false;
                lay.palette.push_back(static_cast<int32_t>(SubChunkClient::zigzagv(v)));
            }
        }
        out.layers.push_back(std::move(lay));
    }

    // 其余字节 = 块实体（网络 NBT 串），原样保留。
    out.blockEntities.assign(r.p + r.off, r.p + r.n);
    return true;
}

// 编码。与 Decode 严格对称（见文件头的「刻意不同」说明）。
inline void Encode(const Chunk& c, std::vector<uint8_t>& out) {
    out.clear();
    out.push_back(c.version);
    out.push_back(static_cast<uint8_t>(c.layers.size()));
    out.push_back(static_cast<uint8_t>(c.index));

    auto put_varint = [&out](uint64_t v) {
        while (true) {
            uint8_t b = static_cast<uint8_t>(v & 0x7F);
            v >>= 7;
            if (v) out.push_back(static_cast<uint8_t>(b | 0x80));
            else { out.push_back(b); break; }
        }
    };
    auto put_zigzag32 = [&put_varint](int32_t v) {
        put_varint(static_cast<uint64_t>(static_cast<uint32_t>((v << 1) ^ (v >> 31))));
    };

    for (const auto& lay : c.layers) {
        out.push_back(static_cast<uint8_t>(lay.bits << 1));
        if (lay.bits == 0) {
            put_zigzag32(lay.single);          // 与 Decode 的读取对称
            continue;
        }
        const size_t words = WordsForBits(lay.bits);
        // 索引按位打包字原样回写；若 Decode 给的数组短于公式值（不应发生），补零保证
        // 输出长度与声明的位宽自洽，避免下游按 words*4 读时越界。
        for (size_t w = 0; w < words; w++) {
            const uint32_t v = (w < lay.indices.size()) ? lay.indices[w] : 0u;
            out.push_back(static_cast<uint8_t>(v & 0xFF));
            out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        }
        put_zigzag32(static_cast<int32_t>(lay.palette.size()));   // paletteCount
        for (int32_t v : lay.palette) put_zigzag32(v);
    }

    out.insert(out.end(), c.blockEntities.begin(), c.blockEntities.end());
}

}  // namespace SubChunkCodec
