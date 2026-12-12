// ============================================================================
//  aes_frame_test.cpp —— M8 帧加密 / 校验和范围 **对照实验**
//
//  目的：用**独立于工程实现**的参考模型，逐字节验证两件事：
//
//   (1) 校验和范围契约：SHA256( counter_le64 || data || sessionKey )[:8]
//       其中「data」在发送侧 = 明文批次（不含校验和）；在接收侧 = 解密后去掉尾部 8 字节。
//       参考实现直接照 Go 契约（4 份外部实现一致）独立书写，与被测零共享。
//
//   (2) 帧加密方式 ↔ 校验和范围：CTR 是**流式 XOR**，因此
//         接收链 = decrypt(整段) -> verify(去尾 8 字节) -> 得明文
//       而「先 verify 后切尾」或「哈希范围含尾部 8 字节」都会失败。
//       本实验用**独立的 CTR 参考**（openssl EVP，仅 XOR 语义）交叉验证：
//         - 正版：Vector 形态可复现参考模型的输出
//         - 反例：范围错位 / 顺序错位必须**不匹配**（防恒真）
//
//  编译（由 stream 侧同源脚本调用）：
//      g++ -std=c++20 -O2 aes_frame_test.cpp \
//          application/Crypto/AES_CTR.cpp -lcrypto -o aes_frame_test
//
//  退出码：0 = 全通过；1 = 有失败
// ============================================================================

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <openssl/evp.h>
#include <openssl/sha.h>

#include "Crypto/AES_CTR.h"

using u8 = unsigned char;
using Bytes = std::vector<u8>;

static int g_pass = 0;
static int g_fail = 0;

static void ok(bool cond, const char* name, const std::string& extra = "") {
    if (cond) {
        ++g_pass;
        std::printf("  PASS  %s%s\n", name, extra.empty() ? "" : ("  " + extra).c_str());
    } else {
        ++g_fail;
        std::printf("  FAIL  %s%s\n", name, extra.empty() ? "" : ("  " + extra).c_str());
    }
}

// ---------------------------------------------------------------------------
// 独立参考实现（照 Go 契约直写，与被测代码零共享）
// ---------------------------------------------------------------------------

// 参考校验和：SHA256( le64(counter) || data || key )[:8]
static Bytes RefChecksum(const Bytes& data, const Bytes& key, uint64_t counter) {
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    u8 ctr[8];
    for (int i = 0; i < 8; ++i) ctr[i] = (u8)((counter >> (8 * i)) & 0xFF);  // little-endian
    SHA256_Update(&ctx, ctr, 8);
    if (!data.empty()) SHA256_Update(&ctx, data.data(), data.size());
    if (!key.empty())  SHA256_Update(&ctx, key.data(), key.size());
    u8 out[32];
    SHA256_Final(out, &ctx);
    return Bytes(out, out + 8);
}

// 参考 CTR 流：把 key[:12] || 00 00 00 02 作为初始计数器块（外部契约形态）。
// 只做 XOR 语义，不掺任何工程的计数器步进逻辑。
class RefCtrStream {
public:
    RefCtrStream(const Bytes& key, const Bytes& iv16) {
        memcpy(ctr_, iv16.data(), 16);
        cipher_ = EVP_aes_256_ctr();
        ctx_ = EVP_CIPHER_CTX_new();
        EVP_EncryptInit_ex(ctx_, cipher_, nullptr, key.data(), ctr_);
    }
    ~RefCtrStream() { if (ctx_) EVP_CIPHER_CTX_free(ctx_); }

    // 原地 XOR（参考模型一次性处理整段，与「分块但计数器连续」等价）
    Bytes Xor(const Bytes& in) {
        Bytes out(in.size() + 16);
        int len = 0;
        EVP_EncryptUpdate(ctx_, out.data(), &len, in.data(), (int)in.size());
        out.resize((size_t)len);
        return out;
    }
private:
    u8 ctr_[16];
    const EVP_CIPHER* cipher_;
    EVP_CIPHER_CTX* ctx_;
};

// 外部契约 IV：key 前 12 字节 + 00 00 00 02
static Bytes ContractIv(const Bytes& key) {
    Bytes iv(key.begin(), key.begin() + 12);
    iv.push_back(0); iv.push_back(0); iv.push_back(0); iv.push_back(2);
    return iv;
}

// 工程形态 IV：key 前 16 字节（Vector AESInitialize 现况）
static Bytes VectorIv(const Bytes& key) {
    return Bytes(key.begin(), key.begin() + 16);
}

static Bytes makeKey() {
    Bytes k(32);
    for (int i = 0; i < 32; ++i) k[i] = (u8)(0x10 + i * 7);   // 确定性伪随机
    return k;
}

static Bytes makeData(size_t n, u8 seed) {
    Bytes d(n);
    for (size_t i = 0; i < n; ++i) d[i] = (u8)((i * 31 + seed * 17) & 0xFF);
    return d;
}

// ===========================================================================
int main() {
    std::printf("=== M8 帧加密 / 校验和范围 对照实验 ===\n\n");

    const Bytes key = makeKey();

    // -----------------------------------------------------------------
    std::printf("[1] 校验和范围：SHA256(le64(counter) || data || key)[:8]\n");
    {
        Bytes data = makeData(4096, 1);
        for (uint64_t c = 0; c < 5; ++c) {
            Bytes a = RefChecksum(data, key, c);
            Bytes b = RefChecksum(data, key, c);
            ok(a == b && a.size() == 8, "同一输入可复现（8 字节）");
        }
        // counter 不同 -> 校验和必然不同（防恒真）
        ok(RefChecksum(data, key, 1) != RefChecksum(data, key, 2),
           "counter 变化 ⇒ 校验和必须不同（防恒真）");
        // data 不同 -> 校验和必然不同
        ok(RefChecksum(makeData(4096, 1), key, 5) != RefChecksum(makeData(4096, 2), key, 5),
           "data 变化 ⇒ 校验和必须不同");
        // key 不同 -> 校验和必然不同
        Bytes k2 = key; k2[0] ^= 0xFF;
        ok(RefChecksum(data, key, 5) != RefChecksum(data, k2, 5),
           "key 变化 ⇒ 校验和必须不同");
    }

    // -----------------------------------------------------------------
    std::printf("\n[2] 范围错位的反例必须失败（否则测试恒真）\n");
    {
        Bytes data = makeData(1024, 3);
        Bytes csum = RefChecksum(data, key, 7);

        // 构造「含尾部 8 字节」的哈希（错误范围：把校验和也吃进哈希）
        Bytes withsum = data; withsum.insert(withsum.end(), csum.begin(), csum.end());
        Bytes wrong = RefChecksum(withsum, key, 7);
        ok(wrong != csum, "「哈希含校验和」与正确值不同（范围错位可被检出）");

        // 构造「少 1 字节」的哈希（off-by-one）
        Bytes short1(data.begin(), data.end() - 1);
        ok(RefChecksum(short1, key, 7) != csum, "「少 1 字节」与正确值不同（off-by-one 可检出）");
    }

    // -----------------------------------------------------------------
    std::printf("\n[3] CTR 覆盖范围：整段 XOR（含首字节）\n");
    {
        Bytes data = makeData(512, 5);
        Bytes oneref(key.begin(), key.end());
        RefCtrStream send(oneref, ContractIv(key));
        // 契约：encrypt 对 data 整段 XOR（Go 在剥 0xfe 后调用，故此处整段）
        Bytes enc = send.Xor(data);

        RefCtrStream recv(oneref, ContractIv(key));
        Bytes dec = recv.Xor(enc);
        ok(dec == data, "同一 IV 的 XOR 往返可复原（流式 CTR）");

        // 反例：换 IV（key[:16]）⇒ 解出错误明文
        RefCtrStream wrongrecv(oneref, VectorIv(key));
        Bytes dec2 = wrongrecv.Xor(enc);
        ok(dec2 != data, "换用 key[:16] 作 IV ⇒ 明文不同（IV 变化可被检出）");
    }

    // -----------------------------------------------------------------
    std::printf("\n[4] 工程 AES_CTR 与参考 CTR 的一致性\n");
    {
        Bytes data = makeData(777, 9);
        Bytes iv = ContractIv(key);

        // 参考：一次整段 XOR
        RefCtrStream ref(key, iv);
        Bytes expect = ref.Xor(data);

        // 被测：AES_CTR::Process 应给出相同结果（IV 见下）
        AES_CTR sut(key, iv);
        Bytes got = sut.Process(data);
        ok(got == expect,
           "AES_CTR(key, key[:12]||00000002) 与参考 CTR 输出逐字节一致",
           "len=" + std::to_string(got.size()) + "/" + std::to_string(expect.size()));

        // 历史缺陷 IV（key[:16]）与契约 IV 的输出必须不同 —— 证明确实是两种线格式
        AES_CTR sut2(key, VectorIv(key));
        Bytes got2 = sut2.Process(data);
        ok(got2 != expect,
           "历史 IV(key[:16]) 与契约 IV 输出不同（确认是**两种线格式**，非等价改写）");
    }

    // -----------------------------------------------------------------
    std::printf("\n[5] 分块 XOR 的计数器连续性（跨调用保持流位置）\n");
    {
        Bytes whole = makeData(4096, 11);
        Bytes iv = ContractIv(key);

        RefCtrStream ref(key, iv);
        Bytes expect = ref.Xor(whole);

        // 被测：拆成 3 段连续 Process（工程按网络帧分块处理）
        AES_CTR sut(key, iv);
        Bytes got;
        size_t cuts[] = { 1000, 1500, 4096 };
        size_t off = 0;
        for (size_t cut : cuts) {
            Bytes seg(whole.begin() + off, whole.begin() + cut);
            Bytes out = sut.Process(seg);
            got.insert(got.end(), out.begin(), out.end());
            off = cut;
        }
        ok(got == expect,
           "分块（1000/500/1596 字节）拼接 == 整段参考输出（计数器跨调用连续）",
           "got=" + std::to_string(got.size()) + " expect=" + std::to_string(expect.size()));
    }

    // -----------------------------------------------------------------
    std::printf("\n[6] 端到端：发送(哈希+追加+加密) → 接收(解密+去尾8+校验)\n");
    {
        Bytes plain = makeData(3000, 13);
        const uint64_t counter = 42;

        // --- 发送侧（照工程 ConnectInstance::SendPacket 的语义）---
        Bytes sendData = plain;                                  // data 原样参与哈希
        Bytes csum = RefChecksum(sendData, key, counter);         // hash 先算
        sendData.insert(sendData.end(), csum.begin(), csum.end()); // 再追加 8 字节
        RefCtrStream sendStream(key, ContractIv(key));
        Bytes wire = sendStream.Xor(sendData);                    // 再整段加密

        // --- 接收侧（照工程 HandlePacket 的语义）---
        RefCtrStream recvStream(key, ContractIv(key));
        Bytes rx = recvStream.Xor(wire);                          // 1) 先整段解密
        ok(rx.size() >= 8, "解密后长度 >= 8");
        Bytes tail(rx.end() - 8, rx.end());                       // 2) 取尾部 8 字节
        Bytes body(rx.begin(), rx.end() - 8);                     // 3) 切掉尾部
        Bytes check = RefChecksum(body, key, counter);            // 4) 用剩余部分算哈希
        ok(check == tail, "端到端：校验和匹配");
        ok(body == plain, "端到端：还原出原明文");

        // 反例 1：用错 counter 校验 ⇒ 必须失败
        ok(RefChecksum(body, key, counter + 1) != tail,
           "counter 错位 ⇒ 校验必须失败");
        // 反例 2：哈希范围含尾部 8 字节 ⇒ 必须失败
        ok(RefChecksum(rx, key, counter) != tail,
           "哈希范围含尾部 8 字节 ⇒ 校验必须失败（范围错位检出）");
    }

    // -----------------------------------------------------------------
    std::printf("\n[7] 长消息（跨 256KiB 块）范围不变式\n");
    {
        Bytes plain = makeData(300 * 1024, 17);
        const uint64_t counter = 12345;
        Bytes csum = RefChecksum(plain, key, counter);
        Bytes sendData = plain;
        sendData.insert(sendData.end(), csum.begin(), csum.end());
        RefCtrStream sendStream(key, ContractIv(key));
        Bytes wire = sendStream.Xor(sendData);

        RefCtrStream recvStream(key, ContractIv(key));
        Bytes rx = recvStream.Xor(wire);
        Bytes tail(rx.end() - 8, rx.end());
        Bytes body(rx.begin(), rx.end() - 8);
        ok(RefChecksum(body, key, counter) == tail && body == plain,
           "300KiB 消息端到端一致");
    }

    std::printf("\n=== 结果：%d 通过 / %d 失败 ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
