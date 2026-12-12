// ============================================================================
//  rotor_equiv_check —— Rotor.h 的 C++ 实现与真身 rotormodule.c 的等价对照
// ============================================================================
//  【被测真身】application/Crypto/Rotor.h    —— 同源 #include，不拷贝
//  【参考真身】application/Python/rotormodule.c —— 线上真正跑的 rotor（以
//       #include 编译进执行体）。tools/_gen_rotor_ref.py 对它做**逐字切片**
//       抽出算法段（只加最小 C 垫片，不改写任何语句）得到 _rotor_ref.inc。
//       ⇒ 「同一份真身算法 vs C++ 复刻」双跑比对，不依赖任何 Python 运行时。
//
//  验证三件事：
//    1) decrypt 逐字节一致（覆盖真实 MCP key 与多种长度/内容）；
//    2) encrypt 逐字节一致；
//    3) 不变量：encrypt(decrypt(x)) == x（同一 key 下 e/d 转子互逆，且每次
//       调用都重放 RTR_init ⇒ 状态不跨调用续接）。
//
//  【阳性对照】tools/rotor_equiv_test.sh 会从真身 Rotor.h 自动生成一份把
//  RTR_advance 回绕语义改错的副本并同驱动双跑 —— 该副本必须失败。
//
//  编译运行：bash tools/rotor_equiv_test.sh
//  退出码：0 = 全部通过；1 = 有 FAIL。
// ============================================================================

#include "Crypto/Rotor.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "_rotor_ref.inc"

// ---- 参考实现驱动：直接调用从真身抽出的 C 代码 ----
static std::string ref_transform(const std::string& key, const std::string& data, bool enc) {
    Rotorobj* r = rotorobj_new(6, (char*)key.c_str());
    if (!r) return std::string("<alloc failed>");
    std::string buf = data;
    if (!buf.empty()) {
        if (enc) RTR_e_region(r, (unsigned char*)&buf[0], (int)buf.size(), TRUE);
        else     RTR_d_region(r, (unsigned char*)&buf[0], (int)buf.size(), TRUE);
    }
    free(r->e_rotor);
    free(r->d_rotor);
    free(r->positions);
    free(r->advances);
    free(r);
    return buf;
}

// init.py 里 _mcp_init_rotor 用的真实密钥
static std::string real_key() {
    const std::string dn = "j2h56ogodh3sk";
    const std::string dt = "=dziaq;";
    const std::string df = "|`o=5v7!\"-276";
    std::string t;
    for (int i = 0; i < 4; ++i) t += dn;
    for (int i = 0; i < 5; ++i) { t += dt; t += dn; t += df; }
    t += "$";
    t += "@";
    for (int i = 0; i < 7; ++i) t += dt;
    for (int i = 0; i < 2; ++i) t += df;
    t += "&";
    t += "]";
    t += "`";
    return t;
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

static std::string pseudo(size_t n, unsigned seed) {
    std::string s;
    s.reserve(n);
    unsigned x = seed * 2654435761u + 1u;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1103515245u + 12345u;
        s.push_back((char)((x >> 16) & 0xFF));
    }
    return s;
}

int main() {
    const std::string rk = real_key();
    if (rk.size() < 60) {
        printf("[FAIL] real key too short: %zu\n", rk.size());
        return 1;
    }

    struct Case { std::string name; const std::string* key; std::string data; };
    const std::string ascii_key = "vector-rotor-key";
    std::vector<Case> cases;
    const size_t lens[] = { 0, 1, 2, 7, 31, 64, 255, 256, 257, 1000 };
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i) {
        Case c;
        char namebuf[64];
        snprintf(namebuf, sizeof(namebuf), "real-key / len=%zu", lens[i]);
        c.name = namebuf;
        c.key = &rk;
        c.data = pseudo(lens[i], (unsigned)(i + 1));
        cases.push_back(c);
    }
    {
        Case c; c.name = "real-key / 全 0x00 300B"; c.key = &rk; c.data = std::string(300, '\0'); cases.push_back(c);
        Case d; d.name = "real-key / 全 0xFF 300B"; d.key = &rk; d.data = std::string(300, (char)0xFF); cases.push_back(d);
        Case e; e.name = "ascii-key / len=200";     e.key = &ascii_key; e.data = pseudo(200, 99); cases.push_back(e);
        Case f; f.name = "ascii-key / len=64";      f.key = &ascii_key; f.data = pseudo(64, 7); cases.push_back(f);
    }

    int fail = 0;
    int case_fail = 0;

    if (cases.size() < 10) {
        printf("[FAIL] case table too small: %zu\n", cases.size());
        return 1;
    }

    for (size_t i = 0; i < cases.size(); ++i) {
        const Case& c = cases[i];
        const std::string& key = *c.key;

        const std::string ref_d = ref_transform(key, c.data, false);
        const std::string ref_e = ref_transform(key, c.data, true);

        Rotor rot_d(key);
        Rotor rot_e(key);
        const std::string got_d = rot_d.decrypt(c.data);
        const std::string got_e = rot_e.encrypt(c.data);

        const bool d_ok = (got_d == ref_d);
        const bool e_ok = (got_e == ref_e);
        const bool ok = d_ok && e_ok;

        printf("[ %s ] %-24s key=%3zuB data=%4zuB\n", ok ? " OK " : "FAIL", c.name.c_str(), key.size(), c.data.size());
        if (!ok) {
            ++fail;
            ++case_fail;
            if (!d_ok) printf("        decrypt ref=%s\n        decrypt got=%s\n",
                              to_hex(ref_d).c_str(), to_hex(got_d).c_str());
            if (!e_ok) printf("        encrypt ref=%s\n        encrypt got=%s\n",
                              to_hex(ref_e).c_str(), to_hex(got_e).c_str());
        }
    }

    // ---- 不变量：encrypt(decrypt(x)) == x（含非空数据）----
    {
        const std::string x = pseudo(511, 12345);
        Rotor a(rk);
        const std::string mid = a.decrypt(x);
        Rotor b(rk);
        if (b.encrypt(mid) != x) {
            printf("[FAIL] round-trip: encrypt(decrypt(x)) != x\n");
            ++fail;
        } else {
            printf("[  OK  ] round-trip encrypt(decrypt(x)) == x\n");
        }
    }

    printf("\n%zu/%zu cases passed, fail=%d\n", cases.size() - case_fail, cases.size(), fail);
    if (fail == 0) printf("RESULT: PASS\n");
    return fail ? 1 : 0;
}
