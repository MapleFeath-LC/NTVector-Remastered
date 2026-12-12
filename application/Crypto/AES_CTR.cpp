#include "AES_CTR.h"
#include <openssl/err.h>
#include <climits>
#include <algorithm>

AES_CTR::AES_CTR(const std::vector<unsigned char>& key, const std::vector<unsigned char>& iv)
    : key_(key), iv_(iv) {

    // 检查密钥长度是否有效
    if (key.size() != 16 && key.size() != 24 && key.size() != 32) {
        throw std::runtime_error("Invalid key size. Must be 16, 24 or 32 bytes.");
    }

    // 检查IV长度是否有效
    if (iv.size() != 16) {
        throw std::runtime_error("Invalid IV size. Must be 16 bytes.");
    }

    // 初始化OpenSSL加密上下文
    ctx_ = EVP_CIPHER_CTX_new();
    if (!ctx_) {
        throw std::runtime_error("Failed to create EVP_CIPHER_CTX");
    }

    const EVP_CIPHER* cipher = nullptr;
    switch (key_.size()) {
    case 16: cipher = EVP_aes_128_ctr(); break;
    case 24: cipher = EVP_aes_192_ctr(); break;
    case 32: cipher = EVP_aes_256_ctr(); break;
    default:
        EVP_CIPHER_CTX_free(ctx_);
        ctx_ = nullptr;
        throw std::runtime_error("Invalid key size");
    }
    // 上下文只初始化一次，之后每次 Process 直接 Update：CTR 的计数器由 OpenSSL
    // 自己跨调用推进，不再由本类“手推 + padding_ 对齐”，分块方式因此不再影响结果。
    if (1 != EVP_EncryptInit_ex(ctx_, cipher, nullptr, key_.data(), iv_.data())) {
        EVP_CIPHER_CTX_free(ctx_);
        ctx_ = nullptr;
        throw std::runtime_error("EncryptInit failed");
    }
}

AES_CTR::~AES_CTR() {
    if (ctx_) {
        EVP_CIPHER_CTX_free(ctx_);
    }
}

std::vector<unsigned char> AES_CTR::Process(const std::vector<unsigned char>& input) {
    if (input.empty()) {
        return {};
    }
    if (!ctx_) {
        throw std::runtime_error("AES_CTR context is not initialized");
    }
    if (input.size() > static_cast<size_t>(INT_MAX)) {
        throw std::runtime_error("AES_CTR input too large");
    }

    // CTR 是流模式：Update 的输出长度恒等于输入长度，不需要 Final（也不需要 padding）。
    std::vector<unsigned char> output(input.size() + EVP_MAX_BLOCK_LENGTH);
    int len = 0;
    if (1 != EVP_EncryptUpdate(
            ctx_, output.data(), &len, input.data(), static_cast<int>(input.size()))) {
        throw std::runtime_error("EncryptUpdate failed");
    }
    output.resize(static_cast<size_t>(len));
    return output;
}
