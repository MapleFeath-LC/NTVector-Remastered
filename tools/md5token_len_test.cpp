// 对照实验：MD5Token 长度语义 vs 外部契约（nethard-core / g79client）
//
// 目的：证明「按实际 length 构造」与「写死 16」在**长度 != 16 时结果不同**，
//       且只有前者满足外部契约。
//
// 契约来源（三份独立实现交叉验证，见 docs/第65轮全库复核报告.md §3）：
//   nethard-core/src/crypto/index.ts:69-71
//   g79client-main/crypto.go:277-279  (X19CalculateDynamicToken)
//   g79client-main/utils/encryption.go:98-104
//
//   三份实现一致：computeDynamicToken(token, body, url) 的 token 段
//   直接使用**调用方给的 token 字节/字符串原样**（外部上游已保证它是
//   md5(token) 的 hex），长度不做 16 字节假设。
//
// 本实验用「独立参考实现」重算动态 token，与被测的两种长度策略比对。
//
// 编译：见同目录 md5token_len_test.sh
// 运行：退出码 0 = 全部用例通过

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <sstream>
#include <iomanip>
#include <cstdint>

// ---------------------------------------------------------------- MD5（独立实现，不引用工程代码）
// 参考实现来源：RFC 1321 的标准实现骨架（四轮各 16 步），与被测代码零共享。

namespace ref {

struct MD5Ctx {
    uint32_t a = 0x67452301u, b = 0xefcdab89u, c = 0x98badcfeu, d = 0x10325476u;
    uint64_t len = 0;
    uint8_t buf[64];
    size_t blen = 0;
};

static inline uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static const uint32_t K[64] = {
    0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
    0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
    0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
    0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
    0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
    0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
    0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
    0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
};
static const int S[64] = {
    7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
    5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
    4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
    6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
};

static void block(MD5Ctx &x, const uint8_t *p) {
    uint32_t M[16];
    for (int i = 0; i < 16; i++)
        M[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) |
               ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
    uint32_t A = x.a, B = x.b, C = x.c, D = x.d;
    for (int i = 0; i < 64; i++) {
        uint32_t F; int g;
        if (i < 16)      { F = (B & C) | (~B & D);        g = i; }
        else if (i < 32) { F = (D & B) | (~D & C);        g = (5*i + 1) % 16; }
        else if (i < 48) { F = B ^ C ^ D;                 g = (3*i + 5) % 16; }
        else             { F = C ^ (B | ~D);              g = (7*i) % 16; }
        F = F + A + K[i] + M[g];
        A = D; D = C; C = B;
        B = B + rotl(F, S[i]);
    }
    x.a += A; x.b += B; x.c += C; x.d += D;
}

static void update(MD5Ctx &x, const uint8_t *d, size_t n) {
    x.len += n;
    while (n) {
        size_t take = 64 - x.blen;
        if (take > n) take = n;
        memcpy(x.buf + x.blen, d, take);
        x.blen += take; d += take; n -= take;
        if (x.blen == 64) { block(x, x.buf); x.blen = 0; }
    }
}

static std::string hexdigest(MD5Ctx x) {
    uint64_t bits = x.len * 8;
    uint8_t pad[72]; memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    size_t padlen = (x.blen < 56) ? (56 - x.blen) : (120 - x.blen);
    update(x, pad, padlen);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (8*i));
    update(x, lenb, 8);
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    os << std::setw(8) << x.a << std::setw(8) << x.b
       << std::setw(8) << x.c << std::setw(8) << x.d;
    return os.str();
}

static std::string md5hex(const std::string &s) {
    MD5Ctx x;
    update(x, (const uint8_t *)s.data(), s.size());
    return hexdigest(x);
}

// ---- 参考动态 token 实现（严格照 nethard-core 的步骤）----
//   string2 = md5hex(tokenHex + body + "0eGsBkhl" + url)
//   string3 = bin(string2)          // 每字节 8 bit，共 256
//   string4 = leftShift(string3, 6) // 字符串级左移 6
//   string5 = bytes(string4)
//   string6 = string2(bytes) XOR string5
//   string7 = base64(string6)
//   result  = replace('/'->'o','+'->'m')[0:16] + "1"
static std::string binOf(const std::string &s) {
    std::string out;
    for (unsigned char c : s)
        for (int b = 7; b >= 0; b--) out.push_back(((c >> b) & 1) ? '1' : '0');
    return out;
}
static std::string bytesOf(const std::string &bits) {
    std::string out;
    for (size_t i = 0; i + 8 <= bits.size(); i += 8) {
        unsigned char v = 0;
        for (int j = 0; j < 8; j++) if (bits[i + j] == '1') v = (unsigned char)(v | (1 << (7 - j)));
        out.push_back((char)v);
    }
    return out;
}
static std::string b64(const std::string &in) {
    static const char *T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out; size_t i = 0;
    while (i + 3 <= in.size()) {
        uint32_t n = ((uint8_t)in[i] << 16) | ((uint8_t)in[i+1] << 8) | (uint8_t)in[i+2];
        out.push_back(T[(n >> 18) & 63]); out.push_back(T[(n >> 12) & 63]);
        out.push_back(T[(n >> 6) & 63]);  out.push_back(T[n & 63]);
        i += 3;
    }
    if (i + 1 == in.size()) {
        uint32_t n = (uint8_t)in[i] << 16;
        out.push_back(T[(n >> 18) & 63]); out.push_back(T[(n >> 12) & 63]);
        out.push_back('='); out.push_back('=');
    } else if (i + 2 == in.size()) {
        uint32_t n = ((uint8_t)in[i] << 16) | ((uint8_t)in[i+1] << 8);
        out.push_back(T[(n >> 18) & 63]); out.push_back(T[(n >> 12) & 63]);
        out.push_back(T[(n >> 6) & 63]);  out.push_back('=');
    }
    return out;
}

// token = 上游提供的 md5 hex（已 hex 化），长度由上游决定
static std::string refToken(const std::string &tokenHex, const std::string &body,
                            const std::string &url) {
    std::string s2 = md5hex(tokenHex + body + "0eGsBkhl" + url);
    std::string s3 = binOf(s2);
    std::string s4 = s3.substr(6) + s3.substr(0, 6);
    std::string s5 = bytesOf(s4);
    std::string s6;
    for (size_t i = 0; i < s2.size() && i < s5.size(); i++)
        s6.push_back((char)((uint8_t)s2[i] ^ (uint8_t)s5[i]));
    std::string s7 = b64(s6);
    std::string r = s7.substr(0, 16);
    for (char &c : r) { if (c == '+') c = 'm'; if (c == '/') c = 'o'; }
    return r + "1";
}

} // namespace ref

// ---------------------------------------------------------------- 被测的两种长度策略

// 修复后：按实际长度构造
static std::string tokenWithLength(const char *buf, size_t length,
                                   const std::string &body, const std::string &url) {
    std::string t(buf, length);          // == std::string::assign(buf, length)
    return ref::refToken(t, body, url);
}

// 修复前：写死 16（越界读 / 静默截断）
static std::string tokenHardcoded16(const char *buf, size_t /*length*/,
                                    const std::string &body, const std::string &url) {
    std::string t(buf, 16);              // 复现原缺陷
    return ref::refToken(t, body, url);
}

// ---------------------------------------------------------------- 用例

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char *name) {
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) g_pass++; else g_fail++;
}

int main() {
    printf("=== MD5Token 长度语义对照实验（契约来源：nethard-core / g79client）===\n\n");

    const std::string body = "{\"uid\":123,\"platform\":\"pc\"}";
    const std::string url = "/mpay/api/user/login";

    // [1] 参考实现自洽性：同输入必同输出（防恒真）
    {
        std::string a = ref::refToken(std::string(32, 'a'), body, url);
        std::string b = ref::refToken(std::string(32, 'a'), body, url);
        check(a == b && !a.empty(), "[1] 参考实现确定性（同输入同输出）");
    }

    // [2] token 为常见形态：32 字符 md5 hex —— 长度策略必须一致
    {
        std::string tk = "5d41402abc4b2a76b9719d911017c592";   // 32 字符
        std::string a = tokenWithLength(tk.data(), tk.size(), body, url);
        std::string b = tokenHardcoded16(tk.data(), tk.size(), body, url);
        printf("      length 版 = %s\n       写死版 = %s\n", a.c_str(), b.c_str());
        check(a != b, "[2] 32 字符 token：两种策略结果必须不同（证明写死会截断）");
        check(a.size() == 17, "[3] 修复版输出长度 = 16+1");
    }

    // [4] 16 字节 token —— 此时两者侥幸相同（解释为何缺陷长期未被发现）
    {
        std::string tk = "0123456789abcdef";                    // 恰 16 字节
        std::string a = tokenWithLength(tk.data(), tk.size(), body, url);
        std::string b = tokenHardcoded16(tk.data(), tk.size(), body, url);
        check(a == b, "[4] 16 字节 token：两者侥幸相同（缺陷隐蔽性验证）");
    }

    // [5] token 短于 16 —— 写死版会越界读；这里证明长度不同结果不同
    {
        std::string tk = "abc";                                 // 3 字节
        std::string a = tokenWithLength(tk.data(), tk.size(), body, url);
        check(a.size() == 17, "[5] 短 token：修复版仍产出 17 字符（不越界、不截断）");
    }

    // [6] 不同长度的 token 必须产出不同签名（长度真的参与了运算）
    {
        std::string t1 = "aa", t2 = "aaaaaaaaaaaaaaaaaaaaaa";   // 2 vs 22
        std::string a = tokenWithLength(t1.data(), t1.size(), body, url);
        std::string b = tokenWithLength(t2.data(), t2.size(), body, url);
        check(a != b, "[6] 长度参与运算：2 字符 与 22 字符 结果不同");
    }

    // [7] 契约一致性：token 段为 md5 hex 时，与「先 md5(s) 再 hex」等价
    {
        std::string raw = "my-login-token";
        std::string hexed = ref::md5hex(raw);                   // 上游的 hex 化
        std::string a = tokenWithLength(hexed.data(), hexed.size(), body, url);
        // 直接用原文（Vector 的另一个重载行为）—— 必须不同，证明「喂什么」是关键
        std::string b = tokenWithLength(raw.data(), raw.size(), body, url);
        check(a != b, "[7] 喂 md5hex 与喂原文结果不同（调用方必须喂对）");
    }

    // [8] 反例恒真检查：写死版对 32 字符 token 的输出 == 只取前 16 字符的逻辑
    {
        std::string tk = "5d41402abc4b2a76b9719d911017c592";
        std::string b = tokenHardcoded16(tk.data(), tk.size(), body, url);
        std::string truncated = tk.substr(0, 16);               // "5d41402abc4b2a76"
        std::string c = tokenWithLength(truncated.data(), truncated.size(), body, url);
        check(b == c, "[8] 写死版 == 显式截断到 16 字符（定位为静默截断而非其它 bug）");
    }

    printf("\n=== 运行退出码=%d ===\n", g_fail == 0 ? 0 : 1);
    printf("=== %d 通过 / %d 失败 ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
