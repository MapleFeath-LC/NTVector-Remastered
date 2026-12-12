// ============================================================================
//  msgpack_compat_check —— MsgPackCompat 与真身 umsgpack.py 的逐字节等价对照
// ============================================================================
//  【被测真身】application/Core/MsgPackCompat.h —— 同源 #include，不拷贝
//  【期望值真身】Launcher/Vector-Android-Launcher/source/umsgpack.py (compatibility=True)
//       用例表 tools/_msgpack_cases.inc 由 tools/_gen_msgpack_cases.py **直接
//       import 真身**派生：用例构造代码与期望字节都来自真身，禁止手写。
//
//  验证三件事：
//    1) 写侧：C++ 构造的 MpValue -> mp_pack 必须等于真身 packb 的字节；
//    2) 读侧：真身字节 -> mp_unpack -> 再 mp_pack 必须回到原字节（读值树正确）；
//    3) 契约：>31 字节字符串必须编成 raw16(0xDA)/raw32(0xDB)，**不得出现 0xD9**。
//       这是本组用例存在的核心理由 —— 服务端不认识 str8，写成 str8 会被判违规。
//
//  【阳性对照】tools/msgpack_compat_test.sh 会从真身自动生成一份把 write_str
//  的 raw16 改成 str8 的副本并同驱动双跑 —— 该副本必须失败。
//
//  编译运行：bash tools/msgpack_compat_test.sh
//  退出码：0 = 全部通过；1 = 有 FAIL。
// ============================================================================

#include "Core/MsgPackCompat.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// 用例构造用的 hex 解码（只服务于本对照实验，不放进生产头）
static std::string hx(const char* h) {
    std::string out;
    if (!h) return out;
    const size_t n = std::strlen(h);
    for (size_t i = 0; i + 1 < n; i += 2) {
        int hi = 0, lo = 0;
        char c;
        c = h[i];
        hi = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
             : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : 0;
        c = h[i + 1];
        lo = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
             : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : 0;
        out.push_back((char)((hi << 4) | lo));
    }
    return out;
}

static std::string to_hex(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char b = (unsigned char)s[i];
        out.push_back(d[b >> 4]);
        out.push_back(d[b & 0x0F]);
    }
    return out;
}

#include "_msgpack_cases.inc"

static bool has_byte(const std::string& s, unsigned char want) {
    for (size_t i = 0; i < s.size(); ++i) {
        if ((unsigned char)s[i] == want) return true;
    }
    return false;
}

int main() {
    int fail = 0;
    int case_fail = 0;

    // ---- 自检：用例表必须非空且规模合理（防「零用例恒真」）----
    if (kMpCaseCount < 20) {
        printf("[FAIL] case table too small: %d\n", kMpCaseCount);
        return 1;
    }

    int raw_contract_checked = 0;   // 命中 >31B 字符串用例的计数（契约必须被真的检验到）

    for (int i = 0; i < kMpCaseCount; ++i) {
        const MpCase& c = kMpCases[i];
        const std::string want = hx(c.want_hex);
        const MpValue v = c.build();

        // ---- 1) 写侧等价 ----
        const std::string got = mp_pack(v);

        // ---- 2) 读侧往返 ----
        MpValue back;
        const bool unpack_ok = mp_unpack(want, back);
        const std::string repacked = unpack_ok ? mp_pack(back) : std::string("<unpack failed>");

        const bool write_ok = (got == want);
        const bool read_ok = unpack_ok && (repacked == want);
        const bool ok = write_ok && read_ok;

        printf("[ %s ] %-34s bytes=%3zu\n", ok ? " OK " : "FAIL", c.name, want.size());
        if (!ok) {
            ++fail;
            ++case_fail;
            if (!write_ok) {
                printf("        write want=%s\n        write got =%s\n",
                       c.want_hex, to_hex(got).c_str());
            }
            if (!read_ok) {
                printf("        read  want=%s\n        read  got =%s\n",
                       c.want_hex, to_hex(repacked).c_str());
            }
        }

        // ---- 3) raw 契约：>31B 的字符串用例不得出现 str8(0xD9) ----
        if (v.is_str() && v.s.size() > 31) {
            ++raw_contract_checked;
            if (has_byte(got, 0xD9)) {
                printf("[FAIL] %-34s 出现 str8(0xD9) —— 服务端会错位\n", c.name);
                ++fail;
            }
            if (!has_byte(got, 0xDA) && !has_byte(got, 0xDB)) {
                printf("[FAIL] %-34s 未使用 raw16/raw32\n", c.name);
                ++fail;
            }
        }
    }

    if (raw_contract_checked < 2) {
        printf("[FAIL] raw 契约未被真正检验（命中用例 %d < 2）\n", raw_contract_checked);
        ++fail;
    }

    printf("\n%d/%d cases passed, fail=%d, raw-contract cases=%d\n",
           kMpCaseCount - case_fail, kMpCaseCount, fail, raw_contract_checked);
    if (fail == 0) printf("RESULT: PASS\n");
    return fail ? 1 : 0;
}
