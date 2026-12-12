#include "AES_GCM.h"

#include <openssl/rand.h>
#include <openssl/err.h>
#include <stdexcept>
#include <iostream>

AesGcm::AesGcm(const std::vector<unsigned char>& key, const std::vector<unsigned char>& iv, bool decrypt)
    : key_(key), iv_(iv) {
    // 初始化OpenSSL上下文
    ctx_ = EVP_CIPHER_CTX_new();
    if (!ctx_) {
        throw std::runtime_error("Failed to create EVP_CIPHER_CTX");
    }
    // S60：初始化失败原来是「打印到 stderr 后 return」—— 对象仍被视为可用，
    // 后续 encrypt() 会在未初始化的上下文上运行。现在失败即释放上下文，
    // valid_ 保持 false，encrypt/decrypt 一律快速失败。
    const int ok = decrypt
        ? EVP_DecryptInit_ex(ctx_, EVP_aes_256_gcm(), NULL, key_.data(), iv_.data())
        : EVP_EncryptInit_ex(ctx_, EVP_aes_256_gcm(), NULL, key_.data(), iv_.data());
    if (1 != ok) {
        std::cerr << "AesGcm: failed to set key and IV" << std::endl;
        EVP_CIPHER_CTX_free(ctx_);
        ctx_ = nullptr;
        valid_ = false;
        return;
    }
    valid_ = true;
}

AesGcm::~AesGcm() {
    // 清理OpenSSL上下文
    if (ctx_) {
        EVP_CIPHER_CTX_free(ctx_);
    }
}

bool AesGcm::encrypt(const std::vector<unsigned char>& plaintext,
    std::vector<unsigned char>& ciphertext) {
    int len;
    // S60：无上下文 / 初始化失败时不要触碰 OpenSSL，直接报失败。
    if (!valid_ || !ctx_) {
        std::cerr << "AesGcm::encrypt called on invalid context" << std::endl;
        return false;
    }

    // 分配足够的空间给密文
    ciphertext.resize(plaintext.size() + EVP_CIPHER_CTX_block_size(ctx_));

    // 提供要加密的明文（EVP 的 inl 参数是 int，长度按 int 传入）
    if (1 != EVP_EncryptUpdate(ctx_, ciphertext.data(), &len, plaintext.data(), (int)plaintext.size())) {
        std::cerr << "Failed to encrypt plaintext" << std::endl;
        return false;
    }
    //ciphertext_len = len;


    // 调整密文大小为实际大小
    ciphertext.resize(plaintext.size());


    return true;
}
bool AesGcm::encrypt(std::vector<unsigned char>& data) {
    if (data.empty()) {
        return true;
    }

    int len;

    // S60：同上，失效上下文一律快速失败（调用方据此丢弃本块，避免明文带签发出）。
    if (!valid_ || !ctx_) {
        std::cerr << "AesGcm::encrypt called on invalid context" << std::endl;
        return false;
    }

    // AES-GCM 是流密码模式，加密后大小不变
    // 但我们仍然需要临时缓冲区来避免覆盖问题
   // std::vector<unsigned char> ciphertext(data.size());

    // 执行加密到临时缓冲区
    if (1 != EVP_EncryptUpdate(ctx_, data.data(), &len, data.data(), (int)data.size())) {
        std::cerr << "Failed to encrypt plaintext" << std::endl;
        return false;
    }

    // 将加密数据移回原数据
    //data = std::move(ciphertext);

    return true;
}

bool AesGcm::decrypt(std::vector<unsigned char>& ciphertext) {
    int len;

    // S60：同上。
    if (!valid_ || !ctx_) {
        std::cerr << "AesGcm::decrypt called on invalid context" << std::endl;
        return false;
    }

    // 分配足够的空间给明文
    //plaintext.resize(ciphertext.size() + EVP_CIPHER_CTX_block_size(ctx_));

    // 提供要解密的密文（EVP 的 inl 参数是 int，长度按 int 传入）
    // S90：形参已是非 const 引用，直接写回调用方缓冲，不再用 C 风格转换去 const。
    if (1 != EVP_DecryptUpdate(ctx_, ciphertext.data(), &len, ciphertext.data(), (int)ciphertext.size())) {
        std::cerr << "Failed to decrypt ciphertext" << std::endl;
        return false;
    }
    //plaintext_len = len;



    // 调整明文大小为实际大小
    //plaintext.resize(ciphertext.size());

    return true;
}

size_t AesGcm::getIvSize() {
    return 12; // GCM推荐使用12字节的IV
}

size_t AesGcm::getTagSize() {
    return 16; // 通常使用16字节的认证标签
}

std::vector<unsigned char> AesGcm::generateRandomIv() {
    std::vector<unsigned char> iv(getIvSize());
    if (1 != RAND_bytes(iv.data(), (int)iv.size())) {
        throw std::runtime_error("Failed to generate random IV");
    }
    return iv;
}