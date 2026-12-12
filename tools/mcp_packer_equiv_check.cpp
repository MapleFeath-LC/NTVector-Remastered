// ============================================================================
//  mcp_packer_equiv_check —— McpPackLogic / McpPacker 与真身 init.py 的逐字等价驱动
// ----------------------------------------------------------------------------
//  期望值**全部**来自 tools/_mcp_packer_cases.inc（由 _gen_mcp_packer_cases.py 从
//  真身 `neox_hash` / `encode_mcs` / `encode_redirect_mcs` / `pack_mcp` 的 AST 切片
//  真跑产生），本文件不含任何手写期望常量。
//
//  只链接 McpPacker.h 的 inline 逻辑层（+ zlib / Rotor / NeoXHash），不链 Python。
// ============================================================================

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "Core/McpPacker.h"

#include "_mcp_packer_cases.inc"

static int g_pass = 0;
static int g_fail = 0;

static void Report(bool ok, const char* group, const std::string& name) {
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %-20s %s\n", group, name.c_str());
    }
}

static int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static std::string Unhex(const std::string& h) {
    std::string out;
    out.reserve(h.size() / 2);
    for (size_t i = 0; i + 1 < h.size(); i += 2) {
        const int a = HexVal(h[i]);
        const int b = HexVal(h[i + 1]);
        if (a < 0 || b < 0) return out;
        out.push_back(static_cast<char>((a << 4) | b));
    }
    return out;
}

static std::string Hex(const std::string& b) {
    static const char* d = "0123456789abcdef";
    std::string o;
    o.reserve(b.size() * 2);
    for (size_t i = 0; i < b.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(b[i]);
        o.push_back(d[c >> 4]);
        o.push_back(d[c & 15]);
    }
    return o;
}

static std::string Clip(const std::string& s, size_t n) {
    return s.size() <= n ? s : s.substr(0, n) + "...";
}

int main() {
    using namespace McpPackLogic;

    // ---- 1) neox_hash -------------------------------------------------------
    for (int i = 0; i < kNeoxHashCaseCount; ++i) {
        const PackHashCase& c = kNeoxHashCases[i];
        const uint32_t got = NeoxHash(c.in);
        Report(got == c.expect, "NeoxHash",
               std::string(c.in) + " -> " + std::to_string(got) + " (want " +
               std::to_string(c.expect) + ")");
    }

    // ---- 2) encode_mcs ------------------------------------------------------
    for (int i = 0; i < kEncodeMcsCaseCount; ++i) {
        const PackHexCase& c = kEncodeMcsCases[i];
        const std::string got = Hex(EncodeMcs(Unhex(c.in_hex)));
        Report(got == c.expect_hex, "EncodeMcs",
               Clip(std::string(c.in_hex), 24) + " -> " + Clip(got, 24));
    }

    // ---- 3) encode_redirect_mcs --------------------------------------------
    for (int i = 0; i < kEncodeRedirectCaseCount; ++i) {
        const PackHexCase& c = kEncodeRedirectCases[i];
        const std::string got = Hex(EncodeRedirectMcs(Unhex(c.in_hex)));
        Report(got == c.expect_hex, "EncodeRedirectMcs",
               Clip(std::string(c.in_hex), 24) + " -> " + Clip(got, 24));
    }

    // ---- 4) _dir_basename ---------------------------------------------------
    for (int i = 0; i < kDirBasenameCaseCount; ++i) {
        const PackStr1Case& c = kDirBasenameCases[i];
        const std::string got = DirBaseName(c.in);
        Report(got == c.expect, "DirBaseName",
               std::string(c.in) + " -> " + got + " (want " + c.expect + ")");
    }

    // ---- 5) _resolve_output_path -------------------------------------------
    for (int i = 0; i < kResolveCaseCount; ++i) {
        const PackStr2Case& c = kResolveCases[i];
        const std::string got = ResolveOutputPath(c.a, c.b);
        Report(got == c.expect, "ResolveOutputPath",
               std::string(c.a) + " + " + c.b + " -> " + got + " (want " + c.expect + ")");
    }

    // ---- 6) _default_cache_dir ---------------------------------------------
    for (int i = 0; i < kCacheDirCaseCount; ++i) {
        const PackStr1Case& c = kCacheDirCases[i];
        const std::string got = DefaultCacheDir(c.in);
        Report(got == c.expect, "DefaultCacheDir",
               std::string(c.in) + " -> " + got + " (want " + c.expect + ")");
    }

    // ---- 7) _to_signed32 ----------------------------------------------------
    for (int i = 0; i < kSigned32CaseCount; ++i) {
        const PackSignedCase& c = kSigned32Cases[i];
        const int32_t got = ToSigned32(c.in);
        Report(got == c.expect, "ToSigned32",
               std::to_string(c.in) + " -> " + std::to_string(got) +
               " (want " + std::to_string(c.expect) + ")");
    }

    // ---- 8) pack_mcp 端到端（编码 + 布局 + 二进制写出） ---------------------
    for (int i = 0; i < kPackCaseCount; ++i) {
        const PackLayoutCase& c = kPackCases[i];
        std::vector<McpPacker::PackInput> inputs;
        for (size_t k = 0; k < c.files.size(); ++k) {
            McpPacker::PackInput in;
            in.rel_py = c.files[k].rel_py;
            in.cached_encoded = Unhex(c.files[k].enc_hex);   // 缓存路径：直接给编码后数据
            in.cached_origin_len = c.files[k].origin_len;
            inputs.push_back(in);
        }
        const std::string sign = Unhex(c.sign_hex);
        const std::string got = McpPacker::PackFromMarshaled(inputs, sign, kPackFixedTimestamp);
        const std::string got_hex = Hex(got);
        const bool ok = (got_hex == c.expect_mcp_hex);
        Report(ok, "PackFromMarshaled", std::string(c.name));
        if (!ok) {
            std::printf("       got  (%zu bytes): %s\n", got.size(), Clip(got_hex, 160).c_str());
            std::printf("       want (%zu bytes): %s\n",
                        std::string(c.expect_mcp_hex).size() / 2,
                        Clip(std::string(c.expect_mcp_hex), 160).c_str());
        }
    }

    std::printf("\nRESULT: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
