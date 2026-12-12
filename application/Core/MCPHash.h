#pragma once
#include <stdint.h>
#include <string.h>
#include "ida_macros.h"
#include "Crypto/BitRotate.h"   // bits::rotl32 / bits::load_le32
class NeoXHash {
public:
    static uint32_t StringIDLegacy(const char* str, int len) {
        if (!str || len < 1) return 0;

        uint32_t A = 0xF4FA8928u;
        uint32_t B = 0x37A8470Eu;
        uint32_t C = 0x7758B42Bu;

        const uint8_t* p = reinterpret_cast<const uint8_t*>(str);

        int i = 0;
        for (; i + 4 <= len; i += 4)
            round(A, B, C, load_le32(p + i));

        if (i < len)
            round(A, B, C, load_tail(p + i, len - i));

        finalize_round(A, B, C, 0x9BE74448u, 0x66F42C48u);
        finalize_round(A, B, C, 0u, 0u);

        return B ^ C;
    }

private:
    // 收敛到 Crypto/BitRotate.h：原本本文件与 Network/TanCodec.h 各有一份
    // 逐行等价的 32 位左旋，且**两份都带同一个缺陷**：n == 0 时执行 x >> 32，
    // 属于 C++ 未定义行为。bits::rotl32 先将 n 归约到 [0,31] 并对 0 显式短路。
    // load_le32 同理：原本项目里有四份等价的 4 字节小端组装。
    static uint32_t rol32(uint32_t x, int n) { return bits::rotl32(x, n); }

    static uint32_t load_le32(const uint8_t* p) { return bits::load_le32(p); }

    static uint32_t load_tail(const uint8_t* p, int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i)
            v |= uint32_t(p[i]) << (i * 8);
        return v;
    }

    static uint32_t reduce_B(uint64_t prod) {
        const uint32_t lo = uint32_t(prod);
        const uint32_t hi = uint32_t(prod >> 32);
        const uint32_t r0 = lo + (hi ? 1u : 0u);
        const uint32_t c0 = r0 < lo ? 1u : 0u;
        const uint32_t r1 = r0 + hi;
        const uint32_t c1 = r1 < hi ? 1u : 0u;
        return r1 + c0 + c1;
    }

    static uint32_t reduce_C(uint64_t prod) {
        const uint32_t lo = uint32_t(prod);
        const uint32_t hi = uint32_t(prod >> 32);
        const uint32_t rhi = rol32(hi, 1);
        const uint32_t r = rhi + lo;
        return r + (r < lo ? 2u : 0u);
    }

    static void round(uint32_t& A, uint32_t& B, uint32_t& C, uint32_t chunk) {
        A = rol32(A, 1);
        const uint32_t salt = A ^ 0x267B0B11u;
        const uint32_t xB = B ^ chunk;
        const uint32_t xC = C ^ chunk;
        const uint32_t m1 = ((xC + salt) & 0xBDEB77DEu) | 0x02040801u;
        const uint32_t m2 = ((xB + salt) & 0x7D7EBBDEu) | 0x00804021u;
        B = reduce_B(uint64_t(m1) * xB);
        C = reduce_C(uint64_t(m2) * xC);
    }

    static void finalize_round(uint32_t& A, uint32_t& B, uint32_t& C,
        uint32_t xor_in, uint32_t xor_out) {
        A = rol32(A, 1);
        const uint32_t salt = A ^ 0x267B0B11u;
        const uint32_t xB = B ^ xor_in;
        const uint32_t xC = C ^ xor_in;
        const uint32_t m1 = ((xC + salt) & 0xBDEB77DEu) | 0x02040801u;
        const uint32_t m2 = ((xB + salt) & 0x7D7EBBDEu) | 0x00804021u;
        B = reduce_B(uint64_t(m1) * xB) ^ xor_out;
        C = reduce_C(uint64_t(m2) * xC) ^ xor_out;
    }
};
