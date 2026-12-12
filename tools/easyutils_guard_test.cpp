// EasyUtils 第 72 轮三处加固的「修复前 / 修复后」动态对照实验。
//
// 覆盖的修复
// ----------
//  R1  Easy::encrypt(message, offset, rounds) 的 offset 下标越界
//      修复前：直接 `shiftTable[offset]`（表长仅 5）。offset >= 5 或 < 0 时读到 .rdata
//              相邻内存（UB），offset 极大（如 INT_MAX）时给随后的 constTable 造出
//              巨量越界下标。Python 侧传参不受本函数控制。
//      修复后：`if (offset < 0 || offset >= kShiftTableLen) return {};`
//  R2  Easy::base64url_encode_s 的尾部填充剥离下标回绕
//      修复前：`size_t len = base64.size(); while (base64[len - 1] == '=') len--;`
//              空串 → base64[SIZE_MAX]；全 '=' 串 → 一路减到 0 后继续回绕。
//      修复后：`while (len > 0 && base64[len - 1] == '=') len--;`
//  R3  Easy::ComputeDynamicToken 固定读 Token 前 16 字节
//      修复前：`StringToHex_s(Token.data(), 16)` —— Token 短于 16 时把
//              **未初始化/相邻**内存一起哈希进动态令牌 ⇒ 令牌不再由输入唯一决定。
//      修复后：`(int)std::min<size_t>(Token.size(), 16)`
//
// 运行模式（argv[1]）
// ------------------
//   new         : 对真身实现跑全部正向断言 + R3 的判别用例（必须 rc=0）
//   old-encrypt : 代码里重建的「修复前 encrypt」，offset=5 → 必须越界（ASAN/崩溃）
//   old-b64     : 代码里重建的「修复前 base64url_encode_s」，32 个 '=' → 必须越界
//   old-token   : 代码里重建的「修复前 ComputeDynamicToken」，4 字节 Token →
//                 固定读 16 字节越过 std::string 的 size()（MSVC ASAN 报
//                 container-overflow）
//
// ⚠ old-* 会终止进程，故必须每次单独起一个进程（脚本按模式逐个调用）。
//
// 构建/运行见 tools/easyutils_guard_test.sh

#include "Crypto/EasyUtils.cpp"   // 真身：Easy 类全定义在此 .cpp（工程既有结构）

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// 独立实现：MD5 与 Base64Encoding
//
// Easy::ComputeDynamicToken 会调用 openssl 的 MD5() 与 SLikeNet 的 Base64Encoding()。
// 本实验不链接 openssl（工程 include/ 下只有头、没有 .lib），SLikeNet 的
// Base64Encoder.cpp 又拖着 memoryoverride.h 一串依赖；因此在此提供**独立实现**
// 以满足链接，并顺带做交叉验证（MD5 先对已知向量自检）。
//
// ⚠ 这两个实现是「另一份实现」，与生产代码无关；只用于让被测函数跑起来。
// ---------------------------------------------------------------------------

static const uint32_t MD5_K[64] = {
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
};
static const int MD5_S[64] = {
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
};

static inline uint32_t md5_rotl(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

// openssl 的 MD5 同名同签名（EasyUtils.cpp 就是这么调的）。
static unsigned char* MD5(const unsigned char* d, size_t n, unsigned char* md) {
    uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;

    std::vector<uint8_t> msg(d, d + n);
    uint64_t bits = (uint64_t)n * 8;
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    for (int i = 0; i < 8; i++) msg.push_back((uint8_t)(bits >> (8 * i)));

    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t M[16];
        for (int i = 0; i < 16; i++) {
            M[i] = (uint32_t)msg[off + i * 4]
                 | ((uint32_t)msg[off + i * 4 + 1] << 8)
                 | ((uint32_t)msg[off + i * 4 + 2] << 16)
                 | ((uint32_t)msg[off + i * 4 + 3] << 24);
        }
        uint32_t A = a0, B = b0, C = c0, D = d0;
        for (int i = 0; i < 64; i++) {
            uint32_t F; int g;
            if (i < 16)      { F = (B & C) | (~B & D);         g = i; }
            else if (i < 32) { F = (D & B) | (~D & C);         g = (5 * i + 1) % 16; }
            else if (i < 48) { F = B ^ C ^ D;                  g = (3 * i + 5) % 16; }
            else             { F = C ^ (B | ~D);               g = (7 * i) % 16; }
            F = F + A + MD5_K[i] + M[g];
            A = D; D = C; C = B;
            B = B + md5_rotl(F, MD5_S[i]);
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }
    uint32_t h[4] = { a0, b0, c0, d0 };
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) md[i * 4 + j] = (unsigned char)(h[i] >> (8 * j));
    }
    return md;
}

static const char B64_MAP[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// SLikeNet Base64Encoding 的等价独立实现（同字母表、同 '=' 填充、末尾补 "\r\n" + NUL）。
// 被测代码只取前 16 个字符，故 CRLF 不影响判据；这里仍照原样补上以免语义漂移。
static int Base64Encoding(const unsigned char* in, int len, char* out) {
    int o = 0, full = len / 3;
    for (int j = 0; j < full; j++) {
        out[o++] = B64_MAP[in[j * 3 + 0] >> 2];
        out[o++] = B64_MAP[((in[j * 3 + 0] << 4) | (in[j * 3 + 1] >> 4)) & 63];
        out[o++] = B64_MAP[((in[j * 3 + 1] << 2) | (in[j * 3 + 2] >> 6)) & 63];
        out[o++] = B64_MAP[in[j * 3 + 2] & 63];
    }
    int rem = len % 3;
    if (rem == 1) {
        out[o++] = B64_MAP[in[full * 3 + 0] >> 2];
        out[o++] = B64_MAP[(in[full * 3 + 0] << 4) & 63];
        out[o++] = '='; out[o++] = '=';
    } else if (rem == 2) {
        out[o++] = B64_MAP[in[full * 3 + 0] >> 2];
        out[o++] = B64_MAP[((in[full * 3 + 0] << 4) | (in[full * 3 + 1] >> 4)) & 63];
        out[o++] = B64_MAP[(in[full * 3 + 1] << 2) & 63];
        out[o++] = '=';
    }
    out[o++] = '\r'; out[o++] = '\n'; out[o] = 0;
    return o;
}

// ---------------------------------------------------------------------------
// 「修复前形态」重建（第 72 轮 diff 左值侧；仅用于证明缺陷真实存在）
// ---------------------------------------------------------------------------
namespace Before {

    static std::string encrypt(const std::string& message, int offset, int rounds) {
        if (message.empty()) return {};
        // ⚠ 修复前的形态：**没有** offset 域检查
        static const uint32_t shiftTable[] = { 0xD0A0601, 0xE090502, 0x30B0704, 0x50B0803, 0xE0B0701 };
        static const uint32_t constTable[] = {
            0xF61E2562, 0xC040B340, 0x265E5A51, 0xE9B6C7AA, 0xA4BEEA44, 0x4BDECFA9, 0xF6BB4B60, 0xBEBFBC70,
            0x655B59C3, 0x8F0CCC92, 0xFFEFF47D, 0x85845DD1, 0x289B7EC6, 0xEAA127FA, 0xD4EF3085, 0x04881D05,
            0x21E1CDE6, 0xC33707D6, 0xF4D50D87, 0x455A14ED, 0xF61E2562, 0xC040B340, 0x265E5A51, 0xE9B6C7AA,
            0xA4BEEA44, 0x4BDECFA9, 0xF6BB4B60, 0xBEBFBC70, 0x655B59C3, 0x8F0CCC92, 0xFFEFF47D, 0x85845DD1,
            0x289B7EC6, 0xEAA127FA, 0xD4EF3085, 0x04881D05, 0x21E1CDE6, 0xC33707D6, 0xF4D50D87, 0x455A14ED
        };
        std::string padded = message;
        while (padded.length() % 4 != 0) padded += '0';
        std::vector<uint32_t> group;
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(padded.c_str());
        for (size_t i = 0; i < padded.length(); i += 4) {
            group.push_back((bytes[i] << 24) | (bytes[i + 1] << 16) | (bytes[i + 2] << 8) | bytes[i + 3]);
        }
        while (group.size() % 64 != 0) group.push_back(0xABCDE987);

        uint32_t shiftBase = shiftTable[offset];      // ← 越界点
        uint32_t s0 = shiftBase & 0xFF, s1 = (shiftBase >> 8) & 0xFF;
        uint32_t s2 = (shiftBase >> 16) & 0xFF, s3 = (shiftBase >> 24) & 0xFF;
        int cb = offset * 4;
        uint32_t c0 = constTable[cb], c1 = constTable[cb + 1];
        uint32_t c2 = constTable[cb + 2], c3 = constTable[cb + 3];
        uint32_t hA = 0x67452301, hB = 0xEFCDAB89, hC = 0x98BADCFE, hD = 0x10325476;
        for (int r = 0; r < rounds; r++) {
            for (size_t i = 0; i < group.size(); i += 4) {
                uint32_t chunk = group[i];
                hA = hB + ((chunk + c0 + (hB & hC | hD & ~hB) + hA) << s0);
                hB = hB + ((hA + chunk + c1 + ((hC & ~hD) | (hD & hB))) << s1);
                hC = hB + ((hA + chunk + c2 + (hB ^ hD ^ hC)) << s2);
                hD = hB + ((hA + chunk + c3 + (hC ^ (hB | hD))) << s3);
            }
        }
        char result[16];
        for (int i = 0; i < 4; i++) {
            result[i] = hA >> (i * 8);
            result[i + 4] = hB >> (i * 8);
            result[i + 8] = hC >> (i * 8);
            result[i + 12] = hD >> (i * 8);
        }
        return std::string(result, 16);
    }

    static std::string base64url_encode_s(const std::string& input) {
        std::string base64 = input;
        for (auto& c : base64) { if (c == '+') c = '-'; if (c == '/') c = '_'; }
        size_t len = base64.size();
        while (base64[len - 1] == '=') len--;   // ← 空串 / 全 '=' 时回绕
        base64.resize(len);
        return base64;
    }

    static void ComputeDynamicToken(const std::string& Token, const std::string& body,
                                    const std::string& url, std::string* result) {
        // DynamicToken 的原实现逻辑（此处只保留到「取 Token 前 16 字节」这一步的差异）
        std::string params = Easy::StringToHex_s(Token.data(), 16);   // ← 固定 16
        params.append(body);
        params.append("0eGsBkhl");
        params.append(url);
        unsigned char md[16];
        MD5((unsigned char*)params.data(), params.length(), md);
        std::string md5hex = Easy::StringToHex_s((char*)md, 16);
        std::string data = Easy::to_binary_string(md5hex);
        data = data.substr(0, 256);
        std::string out = data.substr(6, data.length() - 6) + data.substr(0, 6);
        for (int i = 0; i < 32; i++) {
            std::string text2 = out.substr(i * 8, 8);
            char b = 0;
            for (int j = 0; j < 8; j++) if (text2[7 - j] == '1') b = (char)((int)b | (1 << j));
            md5hex[i] = (char)(b ^ md5hex[i]);
        }
        char* output = new char[md5hex.length() * 2 + 6];
        Base64Encoding((const unsigned char*)md5hex.data(), (int)md5hex.length(), output);
        md5hex = output;
        delete[] output;
        md5hex = md5hex.substr(0, 16);
        for (size_t i = 0; i < md5hex.length(); i++) {
            if (md5hex[i] == '+') md5hex[i] = 'm';
            if (md5hex[i] == '/') md5hex[i] = 'o';
        }
        md5hex += '1';
        result->assign(md5hex);
    }

}  // namespace Before

// ---------------------------------------------------------------------------
// 断言
// ---------------------------------------------------------------------------
static int g_fail = 0;
static void expect(bool cond, const char* name, const std::string& extra = "") {
    std::printf("%s %s%s%s\n", cond ? "[PASS]" : "[FAIL]", name,
                extra.empty() ? "" : "  << ", extra.c_str());
    if (!cond) g_fail++;
}

static bool all_in_iv_bases(const std::string& s) {
    for (char c : s) if (strchr(IV_ASCII_BASE, c) == nullptr) return false;
    return true;
}

// 造一个「长度 4、但尾部字节不同」的 token：
//   reserve 到比 4 大 ⇒ 不是 SSO，data() 后面跟着我们写入的填充字符。
static std::string short_token(char tail) {
    std::string t(64, tail);
    t.resize(4);
    t = "abcd" + std::string(60, tail);   // 保持容量，尾部是 tail
    t.resize(4);
    return t;
}

int main(int argc, char** argv) {
    const char* mode = (argc > 1) ? argv[1] : "new";

    // ---- 先自检独立 MD5 实现（否则后面的交叉验证没有意义）----
    if (strcmp(mode, "new") == 0 || strcmp(mode, "old-token") == 0) {
        auto hex = [](const unsigned char* p) {
            char b[33]; for (int i = 0; i < 16; i++) sprintf(b + i * 2, "%02x", p[i]); b[32] = 0;
            return std::string(b);
        };
        unsigned char md[16];
        const char* v1 = "d41d8cd98f00b204e9800998ecf8427e";
        const char* v2 = "900150983cd24fb0d6963f7d28e17f72";
        const char* v3 = "f96b697d7cb7938d525a2f31aaf161d0";
        MD5((const unsigned char*)"", 0, md);       expect(hex(md) == v1, "MD5(\"\") 向量", hex(md));
        MD5((const unsigned char*)"abc", 3, md);    expect(hex(md) == v2, "MD5(\"abc\") 向量", hex(md));
        MD5((const unsigned char*)"message digest", 14, md);
        expect(hex(md) == v3, "MD5(\"message digest\") 向量", hex(md));
        if (g_fail) { std::printf("--- 独立 MD5 实现不可信，后续结论无效 ---\n"); return 1; }
    }

    // ======================= 修复前形态 =======================
    if (strcmp(mode, "old-encrypt") == 0) {
        std::printf("old-encrypt: 调用 Before::encrypt(\"hello\", 5, 1) —— 期望越界读\n");
        std::string r = Before::encrypt("hello", 5, 1);
        std::printf("RETURNED %zu bytes（若走到这里说明未崩溃）\n", r.size());
        return 0;
    }
    if (strcmp(mode, "old-b64") == 0) {
        std::printf("old-b64: 调用 Before::base64url_encode_s(32 个 '=') —— 期望下标回绕\n");
        std::string r = Before::base64url_encode_s(std::string(32, '='));
        std::printf("RETURNED %zu bytes（若走到这里说明未崩溃）\n", r.size());
        return 0;
    }
    if (strcmp(mode, "old-token") == 0) {
        std::string a = short_token('X'), b = short_token('Y');
        std::string ra, rb;
        // 修复前固定读 16 字节：以下两行会在 StringToHex_s 里越过 a/b 的 size()
        //（MSVC ASAN 的 container-overflow 检测会当场命中并中止）。
        Before::ComputeDynamicToken(a, "body", "url", &ra);
        Before::ComputeDynamicToken(b, "body", "url", &rb);
        // 走到这里说明 ASAN 没抓到 —— 退而用「同长不同尾部 ⇒ 不同令牌」做兜底判据。
        std::printf("a=%s\nb=%s\n", ra.c_str(), rb.c_str());
        expect(ra != rb, "修复前：同长（4 字节）但尾部字节不同的 Token 得到不同令牌（缺陷坐实）");
        std::printf("--- old-token 结束：FAILED=%d ---\n", g_fail);
        return g_fail ? 1 : 0;
    }

    // ======================= 修复后 =======================
    // R1: encrypt offset 域
    for (int off = 0; off <= 4; off++) {
        std::string r = Easy::encrypt("hello", off, 1);
        expect(r.size() == 16, "encrypt offset 合法域 [0,4] 内必须产出 16 字节",
               "offset=" + std::to_string(off) + " size=" + std::to_string(r.size()));
    }
    {
        bool det = true;
        for (int off = 0; off <= 4; off++)
            if (Easy::encrypt("hello", off, 1) != Easy::encrypt("hello", off, 1)) det = false;
        expect(det, "encrypt 对同一输入必须确定（守卫不得引入随机性）");
    }
    {
        const int bad[] = { -1, -100, 5, 6, 100, 0x7fffffff, (int)0x80000000 };
        bool all_empty = true;
        for (int off : bad) if (!Easy::encrypt("hello", off, 1).empty()) all_empty = false;
        expect(all_empty, "encrypt offset 越界（含 INT_MIN/INT_MAX）必须返回空串");
    }
    expect(Easy::encrypt("", 0, 1).empty(), "encrypt 空输入返回空串（原语义不变）");

    // R2: base64url 编解码
    expect(Easy::base64url_encode_s("").empty(), "base64url_encode_s(\"\") 必须为空且不崩");
    expect(Easy::base64url_encode_s(std::string(32, '=')).empty(), "base64url_encode_s(全 '=') 必须为空且不崩");
    expect(Easy::base64url_encode_s("====").empty(), "base64url_encode_s(\"====\") 必须为空");
    expect(Easy::base64url_encode_s("AAAA") == "AAAA", "base64url_encode_s 无填充时原样返回");
    expect(Easy::base64url_encode_s("AA==") == "AA", "base64url_encode_s 剥掉尾部 '='");
    expect(Easy::base64url_encode_s("ABCD+/") == "ABCD-_", "base64url_encode_s 做 URL 安全替换");
    expect(Easy::base64url_decode_s("") == "", "base64url_decode_s(\"\") 不崩");
    expect(Easy::base64url_decode_s("AA") == "AA==", "base64url_decode_s 补 `==` 填充");
    expect(Easy::base64url_decode_s("ABC") == "ABC=", "base64url_decode_s 补 `=` 填充");
    expect(Easy::base64url_decode_s("-_") == "+/==", "base64url_decode_s 反向替换 + 补填充");
    expect(Easy::base64url_decode_s(Easy::base64url_encode_s("AAAA")) == "AAAA",
           "base64url encode/decode 往返一致");

    // GetRandomIV：按值返回、长度与字符集
    expect(Easy::GetRandomIV(0).empty(), "GetRandomIV(0) 为空");
    expect(Easy::GetRandomIV(-5).empty(), "GetRandomIV(负数) 为空");
    for (int n : {1, 8, 16, 32}) {
        std::string iv = Easy::GetRandomIV(n);
        expect((int)iv.size() == n && all_in_iv_bases(iv),
               "GetRandomIV(n) 长度正确且字符集受限", "n=" + std::to_string(n));
    }
    expect(Easy::GetRandomIV(16) != Easy::GetRandomIV(16), "GetRandomIV 两次调用不同（真随机源）");

    // R3: ComputeDynamicToken 只吃 min(|Token|,16) 字节
    {
        std::string a = short_token('X'), b = short_token('Y');
        std::string ra, rb;
        Easy::ComputeDynamicToken(a, "body", "url", &ra);
        Easy::ComputeDynamicToken(b, "body", "url", &rb);
        expect(ra == rb,
               "修复后：4 字节 Token 只哈希这 4 字节 —— 尾部内存不再影响令牌",
               "a=" + ra + " b=" + rb);
        expect(ra.size() == 17 && ra.back() == '1',
               "ComputeDynamicToken 结果形态（16 字符 + '1'）", ra);
        // 16 字节 Token 仍应完整参与哈希（不得把 min() 写成常数 4 之类）
        std::string t16a = std::string(16, 'a'), t16b = std::string(15, 'a') + "b";
        std::string r16a, r16b;
        Easy::ComputeDynamicToken(t16a, "body", "url", &r16a);
        Easy::ComputeDynamicToken(t16b, "body", "url", &r16b);
        expect(r16a != r16b, "16 字节 Token 的第 16 字节必须参与哈希（不得截断过头）");
    }

    std::printf("--- new 结束：FAILED=%d ---\n", g_fail);
    return g_fail ? 1 : 0;
}
