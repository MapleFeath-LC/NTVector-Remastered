#pragma once
#include <openssl/evp.h>
#include <openssl/err.h>
#include <stddef.h>
#include <stdio.h>
#include "Logger.h"

// SHA256 句柄与计算实现。
// 性能：本文件的两个入口在收包（GCM 签名校验）与发包（块签名）两条热路径上**每包各调一次**。
// 原实现每次 EVP_MD_CTX_new/free（一次堆分配 + 内部状态初始化），是热路径上最大的
// 固定开销之一。改为 thread_local 复用：DigestInit 本身即完整重置语义（等价于
// new + init），句柄随线程退出释放。调用方本就分布在接收/发送两个固定线程上，
// thread_local 天然免锁。
//
// ⚠ 同线程内**不得嵌套调用**（两个入口共用同一个 thread_local 上下文）；
//   现有调用点都是「init -> update -> final」一次跑完，不存在嵌套。
namespace sha256_detail {

struct CtxHolder {
    EVP_MD_CTX* ctx;
    CtxHolder() : ctx(EVP_MD_CTX_new()) {}
    ~CtxHolder() { if (ctx) EVP_MD_CTX_free(ctx); }
};

inline EVP_MD_CTX* threadCtx() {
    thread_local CtxHolder t_holder;
    return t_holder.ctx;
}

}  // namespace sha256_detail

// 分段计算 SHA256：把最多三段**互不相邻**的内存按顺序喂给同一个摘要上下文。
// 用途：签名输入天然由「8 字节计数前缀 + 载荷 + 会话密钥」三段组成，原实现为求一次
// 摘要先把整段载荷 memcpy 进临时 vector，再一次性哈希 —— 这次拷贝与载荷等长，是收发
// 热路径上最大的一处纯开销。分段哈希输出与一次性哈希**逐位相同**（SHA256 是流式的）。
// 空段（指针为空或长度为 0）自动跳过。失败时 hash 不写入，调用方必须判返回值。
static bool calculate_sha256_parts(const void* a, size_t aLen,
                                   const void* b, size_t bLen,
                                   const void* c, size_t cLen,
                                   unsigned char* hash) {
    EVP_MD_CTX* mdctx = sha256_detail::threadCtx();
    unsigned int hash_len;

    if (mdctx == NULL) {
        Logger::getInstance().log(LOG_ERROR, "[Sha256] Failed to create context");
        return false;
    }

    if (EVP_DigestInit_ex(mdctx, EVP_sha256(), NULL) != 1) {
        Logger::getInstance().log(LOG_ERROR, "[Sha256] Digest initialization failed");
        return false;
    }

    const struct { const void* p; size_t n; } parts[3] = {
        { a, aLen }, { b, bLen }, { c, cLen }
    };
    for (int i = 0; i < 3; ++i) {
        if (!parts[i].p || parts[i].n == 0) continue;
        if (EVP_DigestUpdate(mdctx, parts[i].p, parts[i].n) != 1) {
            Logger::getInstance().log(LOG_ERROR, "[Sha256] Digest update failed");
            return false;
        }
    }

    if (EVP_DigestFinal_ex(mdctx, hash, &hash_len) != 1) {
        Logger::getInstance().log(LOG_ERROR, "[Sha256] Digest finalization failed");
        return false;
    }

    return true;
}

// 计算 SHA256。返回是否成功：失败时 hash 未被写入，调用方须据此判断，否则会拿栈上
// 未初始化内存做校验比较（结果不确定）。
static bool calculate_sha256(const char* data, int length, unsigned char* hash) {
    return calculate_sha256_parts(data, length > 0 ? static_cast<size_t>(length) : 0,
                                  nullptr, 0, nullptr, 0, hash);
}
