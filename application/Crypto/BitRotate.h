#pragma once

//  位旋转与 4 字节小端读写（header-only，零依赖）
//  原先项目里有四份「4 字节小端组装」的等价实现：

#include <cstdint>

namespace bits {

// 32 位循环左移。n 取 0..31 之外的任何值都安全（先归约到 [0,31]）。
inline uint32_t rotl32(uint32_t x, int n) {
    const int s = n & 31;
    if (s == 0) return x;                 // 显式短路：避免 x >> 32 的未定义行为
    return (x << s) | (x >> (32 - s));
}

inline uint32_t rotr32(uint32_t x, int n) {
    const int s = n & 31;
    if (s == 0) return x;
    return (x >> s) | (x << (32 - s));
}

// 4 字节小端 -> uint32（网络包与哈希里最常见的一种读法）。
inline uint32_t load_le32(const uint8_t* p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

inline uint64_t load_le64(const uint8_t* p) {
    return (uint64_t)load_le32(p) | ((uint64_t)load_le32(p + 4) << 32);
}

// ---- zigzag 编解码 ----
// 项目里原本有五份等价的解码实现（Crypto/BinaryReader.cpp 的 ReadZigZag32/64、
// Packets/SubChunkClient.h 的 zigzagv、Packets/Disconnect.cpp 的 ZigZagDecode32、
// Packets/BlockActorData.cpp 的 readZigZag32/64、Packets/pkt_module.cpp 的
// decode_signed_varint），其中最后一份只在 32 位域运算、与其余 64 位路径不同宽。
// 五份都对，但任何一次协议调整都要改五处 —— 这里收敛成唯一实现。
//
// 语义：(n >> 1) ^ -(n & 1)。取无符号参与运算，保证 >> 是逻辑右移。
inline int32_t zigzag_decode32(uint32_t n) {
    return (int32_t)((n >> 1) ^ (0u - (n & 1u)));
}
inline int64_t zigzag_decode64(uint64_t n) {
    return (int64_t)((n >> 1) ^ (0ull - (n & 1ull)));
}
inline uint32_t zigzag_encode32(int32_t v) {
    const uint32_t u = (uint32_t)v;
    return (u << 1) ^ (0u - (u >> 31));
}
inline uint64_t zigzag_encode64(int64_t v) {
    const uint64_t u = (uint64_t)v;
    return (u << 1) ^ (0ull - (u >> 63));
}

} // namespace bits
