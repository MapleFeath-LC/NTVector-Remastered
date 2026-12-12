#pragma once
#include <openssl/evp.h>
#include <vector>
#include <string>

// AES-256-GCM 封装（会话加密）。
//
// S60/S90 修正：
//   * 默认构造函数原来不初始化 ctx_ —— 析构时 free 一个未初始化的指针（野指针释放）。
//     现在 ctx_ 用类内初始化器置 nullptr，默认构造 = 无上下文、valid()==false。
//   * 构造期「设置 key/IV 失败」原来只打 std::cerr 就 return，对象看起来可用，
//     调用方加密时 OpenSSL 状态未初始化 —— 现在失败即释放上下文并保持 valid()==false，
//     encrypt/decrypt 一律返回 false（调用方据此丢弃本块，不再发出未加密数据）。
//   * 文件内注释原为 GBK 乱码（非 UTF-8 存盘），一并改写为 UTF-8 中文。
class AesGcm {
public:
    AesGcm() = default;
    // 构造函数：用给定密钥与 IV 初始化解密/加密上下文（decrypt=true 表示解密方向）
    AesGcm(const std::vector<unsigned char>& key, const std::vector<unsigned char>& iv, bool decrypt = false);

    // 加密函数
    bool encrypt(const std::vector<unsigned char>& plaintext,
        std::vector<unsigned char>& ciphertext);
    bool encrypt(std::vector<unsigned char>& data);

    // 解密函数（就地写回调用方的缓冲，无需额外缓冲）
    // S90：形参由 const& 改为非 const 引用 —— 原实现用 (unsigned char*)ciphertext.data()
    // 去掉 const 后写入，属于「对 const 对象写」；调用方若传真正的 const 对象即为 UB。
    bool decrypt(std::vector<unsigned char>& ciphertext);

    // 获取IV大小（静态方法）
    static size_t getIvSize();

    // 获取标签大小（静态方法）
    static size_t getTagSize();

    // 生成随机IV（静态方法）
    static std::vector<unsigned char> generateRandomIv();

    // 上下文是否可用（成功构造且 key/IV 设置成功）
    bool valid() const { return valid_; }

    // 析构函数
    ~AesGcm();

private:
    std::vector<unsigned char> key_;
    std::vector<unsigned char> iv_;
    EVP_CIPHER_CTX* ctx_ = nullptr;   // S60：默认构造必须为空，析构才安全
    bool valid_ = false;              // S60：初始化失败标志
};
