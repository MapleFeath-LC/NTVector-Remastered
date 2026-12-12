// ============================================================================
//  rotor_ref_cli —— 把「真身 rotor」（rotormodule.c 的逐字切片 _rotor_ref.inc）
//  暴露成一个行式 CLI，供对照实验的 Python 侧调用。
// ============================================================================
//  为什么需要它：Python 3 已删除内置 rotor 模块，而真身 init.py 的 MCP 校验链
//  （`_mcp_init_rotor` / `_mcp_rotor_decrypt`）依赖 `rotor.newrotor(key).decrypt()`。
//  要在 Python 侧跑真身逻辑，就必须有一个权威 rotor —— 这里用 _gen_rotor_ref.py
//  从 rotormodule.c 逐字抽出的算法段（只加最小 C 垫片，0 处语句改写）。
//
//  ⚠ 这不是被测对象：被测对象是 application/Crypto/Rotor.h 的 C++ 复刻。
//     本 CLI 是**参考真身**（与 rotor_equiv_check.cpp 里用的是同一份切片）。
//
//  协议（stdin/stdout，逐行）：
//      输入  <key_hex> \t <data_hex> \t <e|d>
//      输出  <result_hex>    或  "ERR ..."
// ============================================================================

#include <cmath>      // 真身切片用了 floor()（rotormodule.c 依赖 Python.h 间接引入）
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "_rotor_ref.inc"

namespace {

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool Unhex(const std::string& hex, std::string& out) {
    if (hex.size() % 2 != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = HexVal(hex[i]);
        const int lo = HexVal(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back((char)((hi << 4) | lo));
    }
    return true;
}

std::string ToHex(const std::string& s) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char b = (unsigned char)s[i];
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

}  // namespace

int main() {
    // 逐行处理；行内是 <key_hex>\t<data_hex>\t<mode>，故缓冲区要足够大（hex 是数据两倍）。
    const size_t kBuf = 1u << 22;
    char* line = (char*)malloc(kBuf);
    if (!line) return 1;

    while (fgets(line, (int)kBuf, stdin)) {
        std::string s(line);
        while (!s.empty() && (s[s.size() - 1] == '\n' || s[s.size() - 1] == '\r')) s.erase(s.size() - 1);
        if (s.empty()) continue;

        const size_t t1 = s.find('\t');
        const size_t t2 = (t1 == std::string::npos) ? std::string::npos : s.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos || t2 + 1 >= s.size()) {
            printf("ERR bad line\n");
            fflush(stdout);
            continue;
        }

        const std::string key_hex = s.substr(0, t1);
        const std::string data_hex = s.substr(t1 + 1, t2 - t1 - 1);
        const char mode = s[t2 + 1];

        std::string key, data;
        if (!Unhex(key_hex, key) || !Unhex(data_hex, data)) {
            printf("ERR bad hex\n");
            fflush(stdout);
            continue;
        }

        Rotorobj* r = rotorobj_new(6, (char*)key.c_str());
        if (!r) {
            printf("ERR alloc\n");
            fflush(stdout);
            continue;
        }
        if (!data.empty()) {
            if (mode == 'e') RTR_e_region(r, (unsigned char*)&data[0], (int)data.size(), TRUE);
            else             RTR_d_region(r, (unsigned char*)&data[0], (int)data.size(), TRUE);
        }
        free(r->e_rotor);
        free(r->d_rotor);
        free(r->positions);
        free(r->advances);
        free(r);

        printf("%s\n", ToHex(data).c_str());
        fflush(stdout);
    }

    free(line);
    return 0;
}
