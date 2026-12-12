#include "ECDSA.h"
// ⚠ 必须显式包含：本 TU 抛 std::runtime_error，而 ECDSA.h 只带
// <string>/<vector>/<sstream>。此前靠 <sstream> 在 libstdc++ 里的传递链侥幸成立；
// Android/Termux 用 libc++，传递包含集合不同，会直接编译失败（找不到 runtime_error）。
#include <stdexcept>

std::string ECDSA::sign_es384(const std::string& data, const EC_KEY* ec_key) {
    // S40：**不接管调用方的 EC_KEY 引用**。
    // 原实现用 EVP_PKEY_assign_EC_KEY(pkey, ec_key)：所有权被移交给 pkey，末尾
    // EVP_PKEY_free 会连带释放调用方传入的 key。调用点之所以没出事，是因为它们
    // 都传 EVP_PKEY_get1_EC_KEY()（多取的一份引用正好被 pkey 消耗）—— 这是未写进
    // 任何文档的隐式契约：新调用点若直接传一个「借来的」EC_KEY*，就会在签名返回后
    // 被释放（use-after-free）。
    // 改为 EVP_PKEY_set1_EC_KEY：内部 up_ref 一份，pkey 释放的是自己那份；
    // 调用方保留其原有所有权（get0 借来的指针也安全）。
    if (!ec_key) {
        throw std::runtime_error("sign_es384: null EC_KEY");
    }
    EVP_PKEY* pkey = EVP_PKEY_new();
    if (!pkey) {
        throw std::runtime_error("EVP_PKEY_new failed");
    }

    // 将 EC_KEY 封装进 EVP_PKEY（增加引用计数，不转移所有权）
    // S40：形参是 const 借用指针（与 EVP_PKEY_get0_EC_KEY 的返回类型一致）；
    // EVP_PKEY_set1_EC_KEY 的形参是非 const（旧版 API 签名），但它只做 up_ref、
    // 不修改 key 内容，因此这里去掉 const 是安全的。
    if (EVP_PKEY_set1_EC_KEY(pkey, const_cast<EC_KEY*>(ec_key)) != 1) {
        EVP_PKEY_free(pkey);
        throw std::runtime_error("EVP_PKEY_set1_EC_KEY failed");
    }

    EVP_MD_CTX* md_ctx = EVP_MD_CTX_new();
    if (!md_ctx) {
        EVP_PKEY_free(pkey);
        throw std::runtime_error("EVP_MD_CTX_new failed");
    }

    // 初始化签名上下文
    if (EVP_DigestSignInit(md_ctx, nullptr, EVP_sha384(), nullptr, pkey) != 1) {
        EVP_MD_CTX_free(md_ctx);
        EVP_PKEY_free(pkey);
        throw std::runtime_error("EVP_DigestSignInit failed");
    }

    // 更新数据
    if (EVP_DigestSignUpdate(md_ctx, data.data(), data.size()) != 1) {
        EVP_MD_CTX_free(md_ctx);
        EVP_PKEY_free(pkey);
        throw std::runtime_error("EVP_DigestSignUpdate failed");
    }

    // 获取签名长度
    size_t sig_len;
    if (EVP_DigestSignFinal(md_ctx, nullptr, &sig_len) != 1) {
        EVP_MD_CTX_free(md_ctx);
        EVP_PKEY_free(pkey);
        throw std::runtime_error("EVP_DigestSignFinal failed (1)");
    }

    // 执行签名
    std::vector<unsigned char> sig(sig_len);
    if (EVP_DigestSignFinal(md_ctx, sig.data(), &sig_len) != 1) {
        EVP_MD_CTX_free(md_ctx);
        EVP_PKEY_free(pkey);
        throw std::runtime_error("EVP_DigestSignFinal failed (2)");
    }

    EVP_MD_CTX_free(md_ctx);
    EVP_PKEY_free(pkey);  // 只释放 pkey 自己那份引用（见函数开头的 S40 说明）

    // 转换 DER 格式（ECDSA 签名是 R|S 结构）
    ECDSA_SIG* ec_sig = ECDSA_SIG_new();
    const unsigned char* p = sig.data();
    if (d2i_ECDSA_SIG(&ec_sig, &p, (long)sig_len) == nullptr) {
        ECDSA_SIG_free(ec_sig);   // S40：解析失败时 ec_sig 已由 d2i 返回的仍是空对象，显式释放避免泄漏
        throw std::runtime_error("d2i_ECDSA_SIG failed");
    }

    const BIGNUM* r, * s;
    ECDSA_SIG_get0(ec_sig, &r, &s);

    std::vector<unsigned char> r_bn(48);  // P-384 曲线，R 和 S 各 48 字节
    std::vector<unsigned char> s_bn(48);
    BN_bn2binpad(r, r_bn.data(), 48);
    BN_bn2binpad(s, s_bn.data(), 48);

    ECDSA_SIG_free(ec_sig);

    // 合并 R 和 S
    std::vector<unsigned char> raw_sig;
    raw_sig.insert(raw_sig.end(), r_bn.begin(), r_bn.end());
    raw_sig.insert(raw_sig.end(), s_bn.begin(), s_bn.end());

    return std::string(raw_sig.begin(), raw_sig.end());
}
// S87：删除 EVP_PKEY_AS_EC_KEY / EC_KEY_AS_EVP_PKEY 两个静态辅助函数。
//   前者形参按值接收 EC_KEY*，函数体里 `ECKey = EVP_PKEY_get1_EC_KEY(...)` 只改
//   局部副本 —— 调用方拿不到任何东西，每次调用还净漏一个引用；后者的
//   EVP_PKEY_assign_EC_KEY 与 sign_es384 的 S40 修正方向相反（会接管所有权）。
//   两者在**当前工程内零调用点**（tools/_deadcode 报告亦列为 dead），直接删除，
//   不留下「能编译但语义错误」的 API 供新代码误用。
