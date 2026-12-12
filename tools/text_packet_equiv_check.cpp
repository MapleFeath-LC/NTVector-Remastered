// ============================================================================
//  text_packet_equiv_check —— Text::Deserializ 与 Python 真身 `_on_text_packet` 的等价对照
// ============================================================================
//  【被测】application/Packets/Text.cpp::Text::Deserializ
//  【参考真身】Launcher/Vector-Android-Launcher/source/proton.py 的 `_on_text_packet`
//      tools/_gen_text_packet_cases.py 用 AST **逐字抽取**该函数及其依赖并 exec
//      （注入 pkt / engine / mod_log 桩），期望字段由真身真实执行产生 —— 无手写期望值。
//
//  对照口径（8 个字段逐字节比对）：
//      type | needs_translation | source_name | message | parameters[] |
//      xuid | platform_chat_id | filtered_message
//    C++ 侧字段取自 Text 包类的新字段集（VQ 兼容层），**不经过 Python**。
//
//  ⚠ type==9(OBJECT) 不在对照面内：真身对它不读字段，而 Vector 是网易特化格式，
//     二者不可比（见生成器文件头）。
//
//  编译运行：bash tools/text_packet_equiv_test.sh
//  退出码：0 = 全部通过；1 = 有 FAIL。
// ============================================================================

#include "Text.h"
#include "Logger.h"     // 桩：Text.cpp 里的 LOG 宏需要链接符号

#include <cstdio>
#include <string>
#include <vector>

#include "_text_packet_cases.inc"

// ---------------------------------------------------------------------------
//  Logger / Params 桩（Params::logger 恒 false ⇒ LOG 宏第一层短路）
// ---------------------------------------------------------------------------
Logger::Logger() : enabledCategories_(0), colorEnabled_(false) {}

Logger& Logger::getInstance() {
    static Logger kInstance;
    return kInstance;
}

bool Params::logger = false;

namespace {

std::string Hex(const std::string& s) {
    static const char kH[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char b = (unsigned char)s[i];
        out.push_back(kH[b >> 4]);
        out.push_back(kH[b & 0x0F]);
    }
    return out;
}

std::string JoinHex(const std::vector<std::string>& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += ",";
        out += Hex(v[i]);
    }
    return out;
}

// 与 Python 生成器完全相同的行格式
std::string Row(const Text& t) {
    return std::to_string((int)t.type) + "|" +
           (t.needs_translation ? "1" : "0") + "|" +
           Hex(t.source_name) + "|" + Hex(t.message) + "|" + JoinHex(t.parameters) + "|" +
           Hex(t.xuid) + "|" + Hex(t.platform_chat_id) + "|" + Hex(t.filtered_message);
}

bool Unhex(const std::string& h, std::string& out) {
    if (h.size() % 2 != 0) return false;
    out.clear();
    out.reserve(h.size() / 2);
    for (size_t i = 0; i < h.size(); i += 2) {
        auto v = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = v(h[i]), lo = v(h[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back((char)((hi << 4) | lo));
    }
    return true;
}

}  // namespace

int main() {
    if (kTextCaseCount < 20) {
        printf("[FAIL] case table too small: %zu\n", kTextCaseCount);
        return 1;
    }

    int fail = 0;
    for (size_t i = 0; i < kTextCaseCount; ++i) {
        const TextCase& c = kTextCases[i];

        std::string payload;
        if (!Unhex(c.payload_hex, payload)) {
            printf("[FAIL] %-28s payload hex decode failed\n", c.name);
            ++fail;
            continue;
        }

        Text t;
        t.Deserializ(std::vector<unsigned char>(payload.begin(), payload.end()));

        const std::string got = Row(t);
        const bool ok = (got == c.expect);
        printf("[ %s ] %s\n", ok ? " OK " : "FAIL", c.name);
        if (!ok) {
            ++fail;
            printf("        exp=%s\n        got=%s\n", c.expect, got.c_str());
        }
    }

    printf("\n%zu cases, fail=%d\n", kTextCaseCount, fail);
    if (fail == 0) printf("RESULT: PASS\n");
    return fail ? 1 : 0;
}
