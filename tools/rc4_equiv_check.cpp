// ============================================================================
//  rc4_equiv_check —— RC4 的 C++ 实现与 Python 真身的等价性对照实验
// ============================================================================
//  【被测真身】application/Crypto/RC4.h —— 同源 #include，不拷贝、不重写
//  【期望值真身】Launcher/Vector-Android-Launcher/source/RC4.py
//       期望表 tools/_rc4_vectors.inc 由 tools/_gen_rc4_vectors.py **直接
//       import 上面那份真身**生成 —— 禁止手写期望值（手写等于自证）。
//
//  验证三件事：
//    1) 逐组 hex 比对：真实反作弊 key / 单字节 key / 31B key / 256B key /
//       长数据 1000B / 全 0xFF —— C++ 输出必须与 Python 逐字节一致；
//    2) 对称性不变量：transform(transform(x)) == x（RC4 是自逆的）；
//    3) 空 key：Python 抛 ValueError，C++ 侧约定 ok()==false 且返回空串。
//
//  【阳性对照】tools/rc4_equiv_test.sh 会从真身自动生成一份**故意改坏**的
//  副本并同驱动双跑 —— 该副本必须失败，否则说明本检查器恒真。
//
//  编译运行：bash tools/rc4_equiv_test.sh
//  退出码：0 = 全部通过；1 = 有 FAIL。
// ============================================================================

#include "Crypto/RC4.h"

#include <cstdio>
#include <cstring>
#include <string>

#include "_rc4_vectors.inc"

static int hex_nib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static std::string from_hex(const char* h) {
    std::string out;
    if (!h) return out;
    const size_t n = std::strlen(h);
    if (n % 2 != 0) return out;
    out.reserve(n / 2);
    for (size_t i = 0; i < n; i += 2) {
        const int hi = hex_nib(h[i]);
        const int lo = hex_nib(h[i + 1]);
        if (hi < 0 || lo < 0) return std::string();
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

int main() {
    int fail = 0;
    int vector_fail = 0;

    // ---- 自检：向量表本身必须有效 ----
    // 防止 .inc 被清空/截断后「零用例 ⇒ 全过」这种恒真假绿。
    if (kRc4VectorCount < 5) {
        printf("[FAIL] vector table too small: %d\n", kRc4VectorCount);
        ++fail;
    }
    {
        int nonempty = 0;
        for (int i = 0; i < kRc4VectorCount; ++i) {
            if (kRc4Vectors[i].want_hex && kRc4Vectors[i].want_hex[0]) ++nonempty;
        }
        if (nonempty < 5) {
            printf("[FAIL] too few non-empty expectations: %d\n", nonempty);
            ++fail;
        }
    }

    for (int i = 0; i < kRc4VectorCount; ++i) {
        const Rc4Vector& v = kRc4Vectors[i];
        const std::string key  = from_hex(v.key_hex);
        const std::string data = from_hex(v.data_hex);
        const std::string want = from_hex(v.want_hex);

        std::string got;
        bool ok = true;
        if (key.empty()) {
            // 空 key 约定：不可用且产出空串（Python 侧等价行为是抛 ValueError）
            Rc4Cipher c(key);
            got = c.transform(data);
            ok = (!c.ok() && got.empty());
        } else {
            Rc4Cipher c(key);
            got = c.transform(data);
            ok = c.ok();
        }

        const bool match = (ok && got == want);
        printf("[ %s ] %-30s key=%2zuB data=%4zuB\n",
               match ? " OK " : "FAIL", v.name, key.size(), data.size());
        if (!match) {
            printf("        want=%s\n        got =%s\n",
                   to_hex(want).c_str(), to_hex(got).c_str());
            ++fail;
            ++vector_fail;
        }

        // ---- 对称性不变量：同一 key 再跑一次必须还原明文 ----
        if (!key.empty()) {
            Rc4Cipher c2(key);
            if (c2.transform(got) != data) {
                printf("[FAIL] %-30s round-trip mismatch\n", v.name);
                ++fail;
            }
        }
    }

    const int passed = kRc4VectorCount - vector_fail;
    printf("\n%d/%d vectors passed, fail=%d\n", passed, kRc4VectorCount, fail);
    if (fail == 0) printf("RESULT: PASS\n");
    return fail ? 1 : 0;
}
