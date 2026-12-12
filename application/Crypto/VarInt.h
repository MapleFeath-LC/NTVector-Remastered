#pragma once
// 协议 varint（无符号 LEB128）与 zigzag 的唯一实现。
// 此前同一契约有 3 份实现（BinaryWriter / SubChunkClient / NbtIo），任一处写错就是
// 线上错位 + 服务端 bad_packet，从日志上极难定位；现在语义只在此定义，各层只做适配
// （写进数组 / 写进 vector；NbtIo 因自带写入抽象保留薄封装）。
// 契约：每字节低 7 位数据、最高位「还有后续」，低 7 位先出。
// zigzag：n -> 2|n|-1（负数映射到正奇数）；⚠ 必须用无符号运算，负数左移是 UB。

#include <cstdint>
#include <vector>

namespace varint {

// 写进调用方给的字节数组（至少 10 字节：64 位 LEB128 最多 10 字节）。返回写入长度。
inline size_t EncodeVarUInt(uint64_t value, uint8_t* out) {
    size_t len = 0;
    do {
        uint8_t byte = static_cast<uint8_t>(value & 0x7F);
        value >>= 7;
        if (value != 0) byte = static_cast<uint8_t>(byte | 0x80);
        out[len++] = byte;
    } while (value != 0);
    return len;
}

// 有符号 64 位按 zigzag 展开后再 LEB128。最多 10 字节。
inline size_t EncodeVarInt(int64_t value, uint8_t* out) {
    const uint64_t uval = static_cast<uint64_t>(value);
    // (uval << 1) ^ (0 - (uval >> 63)) 与 (v << 1) ^ (v >> 63) 位模式完全相同，
    // 但全程无符号，不触发 UB。
    const uint64_t zigzag = (uval << 1) ^ (0ULL - (uval >> 63));
    return EncodeVarUInt(zigzag, out);
}

// 追加到 std::vector：包体拼装最常用的形态。
inline void AppendVarUInt(std::vector<uint8_t>& out, uint64_t value) {
    uint8_t buf[10];
    const size_t n = EncodeVarUInt(value, buf);
    out.insert(out.end(), buf, buf + n);
}

inline void AppendVarInt(std::vector<uint8_t>& out, int64_t value) {
    uint8_t buf[10];
    const size_t n = EncodeVarInt(value, buf);
    out.insert(out.end(), buf, buf + n);
}

// 32 位有符号 zigzag（ItemStackRequest / 子区块请求里用得最多）。
inline void AppendZigZag32(std::vector<uint8_t>& out, int32_t value) {
    const uint32_t u = static_cast<uint32_t>(value);
    const uint32_t zz = (u << 1) ^ static_cast<uint32_t>(-static_cast<int32_t>(u >> 31));
    AppendVarUInt(out, zz);
}

} // namespace varint
