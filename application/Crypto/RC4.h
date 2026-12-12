#pragma once
//  Rc4Cipher —— RC4 流密码（纯 C++，header-only）
//  用途：网易 MC 服务端 MCP 反作弊校验链里，需要先用 RC4 从校验串中解出两个
//  ⚠ 类名不叫 `RC4`：OpenSSL 的 <openssl/rc4.h> 在全局命名空间里有一个同名的

#include <cstdint>
#include <cstddef>
#include <string>
#include <utility>   // std::swap

class Rc4Cipher {
public:
    explicit Rc4Cipher(const std::string& key) { reset(key); }

    // 重新装载 key（等价 Python 的 RC4(key)）
    void reset(const std::string& key) {
        for (int i = 0; i < 256; ++i) S_[i] = (uint8_t)i;
        i_ = 0;
        j_ = 0;

        const size_t klen = key.size();
        if (klen == 0) {          // Python: raise ValueError("RC4 key must not be empty")
            ok_ = false;
            return;
        }
        ok_ = true;

        uint8_t j = 0;
        for (int i = 0; i < 256; ++i) {
            j = (uint8_t)(j + S_[i] + (uint8_t)key[(size_t)i % klen]);
            std::swap(S_[i], S_[j]);
        }
        // 注意：Python 的 PRGA 从 i = j = 0 起跑（KSA 收尾时的 j 不沿用）。
        i_ = 0;
        j_ = 0;
    }

    bool ok() const { return ok_; }

    // 对称变换：密文进 -> 明文出；明文进 -> 密文出。key 无效时返回空串。
    std::string transform(const std::string& data) {
        if (!ok_) return std::string();

        std::string out(data.size(), '\0');
        uint8_t i = i_;
        uint8_t j = j_;
        for (size_t k = 0; k < data.size(); ++k) {
            i = (uint8_t)(i + 1);
            j = (uint8_t)(j + S_[i]);
            std::swap(S_[i], S_[j]);
            out[k] = (char)(uint8_t)((uint8_t)data[k] ^ S_[(uint8_t)(S_[i] + S_[j])]);
        }
        i_ = i;
        j_ = j;
        return out;
    }

private:
    uint8_t S_[256];
    uint8_t i_;
    uint8_t j_;
    bool    ok_;
};

// 一次性变换（等价 Python 的模块级 rc4_decrypt(key, data) / rc4_encrypt）。
// 每次调用新建独立状态，不会与上一次的 keystream 续接。
inline std::string rc4_transform(const std::string& key, const std::string& data) {
    Rc4Cipher c(key);
    return c.transform(data);
}
