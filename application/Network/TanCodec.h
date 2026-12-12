#pragma once
// Tan（网易本地联机）协议公共编解码。
// TanHost.cpp（房主）与 TanLobby.cpp（进房）此前各自复制了一份
// ChaCha8 / 帧头 / 大端标量 / Cursor；这里收敛为唯一实现，
// 改协议只需改本文件。

#include <algorithm>
#include "Crypto/BitRotate.h"   // bits::rotl32
#include <cstdint>
#include <cstring>
#include <string>

namespace tanproto {

//  ChaCha8（Tan 数据包加密）
//  Go 侧使用 chacha8.NewUnauthenticatedCipher(key32, nonce12)：RFC 7539 的
//  32 位计数器 + 96 位 nonce 布局，只是轮数从 20 降到 8。
class ChaCha8 {
public:
    ChaCha8(const std::string& key, const unsigned char* nonce) {
        static const char* sigma = "expand 32-byte k";
        for (int i = 0; i < 4; i++) state_[i] = (uint32_t)sigma[i * 4] |
            ((uint32_t)sigma[i * 4 + 1] << 8) | ((uint32_t)sigma[i * 4 + 2] << 16) |
            ((uint32_t)sigma[i * 4 + 3] << 24);
        for (int i = 0; i < 8; i++) {
            state_[4 + i] = (uint32_t)(uint8_t)key[i * 4] |
                ((uint32_t)(uint8_t)key[i * 4 + 1] << 8) |
                ((uint32_t)(uint8_t)key[i * 4 + 2] << 16) |
                ((uint32_t)(uint8_t)key[i * 4 + 3] << 24);
        }
        state_[12] = 0;   // counter
        state_[13] = (uint32_t)(uint8_t)nonce[0] | ((uint32_t)(uint8_t)nonce[1] << 8) |
            ((uint32_t)(uint8_t)nonce[2] << 16) | ((uint32_t)(uint8_t)nonce[3] << 24);
        state_[14] = (uint32_t)(uint8_t)nonce[4] | ((uint32_t)(uint8_t)nonce[5] << 8) |
            ((uint32_t)(uint8_t)nonce[6] << 16) | ((uint32_t)(uint8_t)nonce[7] << 24);
        state_[15] = (uint32_t)(uint8_t)nonce[8] | ((uint32_t)(uint8_t)nonce[9] << 8) |
            ((uint32_t)(uint8_t)nonce[10] << 16) | ((uint32_t)(uint8_t)nonce[11] << 24);
    }

    // 与 Go 的 chacha8 Cipher 行为一致：跨包是**连续流**，并且按字节消耗
    // 密钥流。13 字节的包只应消耗 13 字节，剩余 51 字节留给下一个包；
    // 若像早期实现那样整块丢弃，第二个包就会用错密钥流（表现为解出的
    // packet id 是乱值，例如 50386，而它其实是 TanNotifyServerReady）。
    void xor_stream(std::string& data) {
        size_t i = 0;
        while (i < data.size()) {
            if (offset_ >= 64) {
                keystream(block_);
                offset_ = 0;
            }
            const size_t n = (std::min)((size_t)(64 - offset_), data.size() - i);
            for (size_t k = 0; k < n; k++) {
                data[i + k] = (char)(data[i + k] ^ block_[offset_ + k]);
            }
            offset_ += n;
            i += n;
        }
    }

private:
    // 收敛到 bits::rotl32（原本与 Core/MCPHash.h 的 rol32 逐行等价，
    // 且两份在 n == 0 时都会执行 x >> 32 —— 未定义行为）。
    static uint32_t rotl(uint32_t x, int n) { return bits::rotl32(x, n); }

#define QR(a, b, c, d) \
        a += b; d ^= a; d = rotl(d, 16); \
        c += d; b ^= c; b = rotl(b, 12); \
        a += b; d ^= a; d = rotl(d, 8);  \
        c += d; b ^= c; b = rotl(b, 7)

    void keystream(unsigned char out[64]) {
        uint32_t x[16];
        for (int i = 0; i < 16; i++) x[i] = state_[i];
        // ChaCha8 = 4 个双轮（8 轮）
        for (int i = 0; i < 4; i++) {
            QR(x[0], x[4], x[8],  x[12]);
            QR(x[1], x[5], x[9],  x[13]);
            QR(x[2], x[6], x[10], x[14]);
            QR(x[3], x[7], x[11], x[15]);
            QR(x[0], x[5], x[10], x[15]);
            QR(x[1], x[6], x[11], x[12]);
            QR(x[2], x[7], x[8],  x[13]);
            QR(x[3], x[4], x[9],  x[14]);
        }
        for (int i = 0; i < 16; i++) {
            uint32_t v = x[i] + state_[i];
            out[i * 4]     = (unsigned char)(v & 0xFF);
            out[i * 4 + 1] = (unsigned char)((v >> 8) & 0xFF);
            out[i * 4 + 2] = (unsigned char)((v >> 16) & 0xFF);
            out[i * 4 + 3] = (unsigned char)((v >> 24) & 0xFF);
        }
        // 计数器自增（32 位；单次进房的数据量远小于 2^32 个块）
        if (++state_[12] == 0) {
            if (++state_[13] == 0) {
                if (++state_[14] == 0) ++state_[15];
            }
        }
    }
#undef QR

    uint32_t state_[16]{};
    unsigned char block_[64]{};   // 当前 64 字节密钥流块
    size_t offset_ = 64;          // 块内已消耗字节数（64 表示需要生成下一块）
};

//  帧头与加密
// Tan 帧头：0xFE 0xE3 0x01 + [加密](uint16 BE packet id + payload)
inline const unsigned char kMagic[3] = { 0xFE, 0xE3, 0x01 };
inline const unsigned char kNonce[12] = {
    0x31, 0x36, 0x33, 0x20, 0x4e, 0x65, 0x74, 0x45, 0x61, 0x73, 0x65, 0x0a
};

//  包体标量（Tan 包体全部是 BigEndian）与字符串
inline std::string be16(uint16_t v) {
    std::string s(2, '\0');
    s[0] = (char)((v >> 8) & 0xFF);
    s[1] = (char)(v & 0xFF);
    return s;
}

inline std::string be32(uint32_t v) {
    std::string s(4, '\0');
    s[0] = (char)((v >> 24) & 0xFF);
    s[1] = (char)((v >> 16) & 0xFF);
    s[2] = (char)((v >> 8) & 0xFF);
    s[3] = (char)(v & 0xFF);
    return s;
}

inline std::string be64(uint64_t v) {
    std::string s(8, '\0');
    for (int i = 0; i < 8; i++) s[i] = (char)((v >> (56 - i * 8)) & 0xFF);
    return s;
}

// Tan 的 StringUTF = uint16 大端长度 + UTF-8 字节
inline std::string str_utf16(const std::string& s) {
    return be16((uint16_t)s.size()) + s;
}

// Tan 的 Uint8String = uint8 长度 + UTF-8 字节
inline std::string str_u8(const std::string& s) {
    std::string out(1, (char)(uint8_t)s.size());
    out += s;
    return out;
}

inline std::string encode_frame(uint16_t id, const std::string& payload, ChaCha8* enc) {
    std::string body = be16(id) + payload;
    if (enc) enc->xor_stream(body);
    std::string out(kMagic, kMagic + 3);
    out += body;
    return out;
}

inline bool decode_frame(const std::string& raw, ChaCha8* dec,
                         uint16_t* id, std::string* payload, std::string* err) {
    if (raw.size() < 3 || std::memcmp(raw.data(), kMagic, 3) != 0) {
        if (err) *err = "Tan 帧头不是 0xFE 0xE3 0x01";
        return false;
    }
    std::string body = raw.substr(3);
    if (dec) dec->xor_stream(body);
    if (body.size() < 2) {
        if (err) *err = "Tan 帧缺少包头";
        return false;
    }
    *id = (uint16_t)(((uint8_t)body[0] << 8) | (uint8_t)body[1]);
    *payload = body.substr(2);
    return true;
}

//  包体读取（Tan 包体全部是 BigEndian 标量）
struct Cursor {
    const std::string& s;
    size_t p = 0;
    explicit Cursor(const std::string& str) : s(str) {}

    bool u8(uint8_t* v) {
        if (p + 1 > s.size()) return false;
        *v = (uint8_t)s[p++]; return true;
    }
    bool i8(int8_t* v) {
        uint8_t b = 0; if (!u8(&b)) return false;
        *v = (int8_t)b; return true;
    }
    bool u16(uint16_t* v) {
        if (p + 2 > s.size()) return false;
        *v = (uint16_t)(((uint8_t)s[p] << 8) | (uint8_t)s[p + 1]); p += 2; return true;
    }
    bool u32(uint32_t* v) {
        if (p + 4 > s.size()) return false;
        *v = ((uint32_t)(uint8_t)s[p] << 24) | ((uint32_t)(uint8_t)s[p + 1] << 16) |
             ((uint32_t)(uint8_t)s[p + 2] << 8) | (uint32_t)(uint8_t)s[p + 3];
        p += 4; return true;
    }
    bool u64(uint64_t* v) {
        if (p + 8 > s.size()) return false;
        uint64_t r = 0;
        for (int i = 0; i < 8; i++) r = (r << 8) | (uint8_t)s[p + i];
        p += 8; *v = r; return true;
    }
    bool str_u8(std::string* out) {
        uint8_t n = 0; if (!u8(&n)) return false;
        if (p + n > s.size()) return false;
        out->assign(s, p, n); p += n; return true;
    }
    bool str_utf16(std::string* out) {
        uint16_t n = 0; if (!u16(&n)) return false;
        if (p + n > s.size()) return false;
        out->assign(s, p, n); p += n; return true;
    }
    bool boolean(bool* out) {
        uint8_t b = 0; if (!u8(&b)) return false;
        *out = b != 0; return true;
    }
};

} // namespace tanproto
