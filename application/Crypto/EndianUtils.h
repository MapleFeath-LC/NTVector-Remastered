#pragma once
#include <cstddef>
#include <cstring>

// 字节序翻转工具。生产代码已改为逐字节按 little-endian 组装/写出
//（见 BinaryReader/BinaryWriter 的说明），本工具仅供 tools/binary_endian_test.cpp
// 复现「修复前旧算法」作对照组。
class EndianUtils {
public:
    template <typename T>
    static T SwapEndian(T value) {
        unsigned char bytes[sizeof(T)];
        std::memcpy(bytes, &value, sizeof(T));
        for (size_t i = 0; i < sizeof(T) / 2; ++i) {
            const unsigned char tmp = bytes[i];
            bytes[i] = bytes[sizeof(T) - 1 - i];
            bytes[sizeof(T) - 1 - i] = tmp;
        }
        T out;
        std::memcpy(&out, bytes, sizeof(T));
        return out;
    }
};
