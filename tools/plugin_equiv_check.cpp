// ============================================================================
//  plugin_equiv_check —— PluginLogic 纯逻辑层 vs 真身 init.py 的逐字等价驱动
// ----------------------------------------------------------------------------
//  期望值**全部**来自 tools/_plugin_cases.inc（由 _gen_plugin_cases.py 从真身
//  `_file_to_plugin` / `_scan_changes` 的 AST 切片真跑产生），本文件不含任何手写
//  的期望常量。
//
//  只链接 PluginManager.h 的 inline 逻辑层 ⇒ 不需要 Python.h / 文件系统。
// ============================================================================

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "Core/PluginManager.h"

#include "_plugin_cases.inc"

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

static std::string Join(const std::vector<std::string>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ",";
        s += v[i];
    }
    return s + "]";
}

int main() {
    using namespace PluginLogic;

    // ---- 1) _file_to_plugin -------------------------------------------------
    // 真身收的是绝对路径、内部先 relpath；这里同样先 RelPath 再判后缀，
    // 与真身的完整行为（含尾斜杠归一等 relpath 语义）逐字对齐。
    for (int i = 0; i < kFileToPluginCaseCount; ++i) {
        const PluginStrCase& c = kFileToPluginCases[i];
        const std::string got = FileToPlugin(RelPath(kPluginScriptsDir, c.in));
        Report(got == c.expect, "FileToPlugin",
               std::string(c.in) + " -> " + got + " (want " + c.expect + ")");
    }

    // ---- 2) IsMcpEntry（真身 load_all_plugins 的 item.endswith('.mcp')） ----
    for (int i = 0; i < kMcpEntryCaseCount; ++i) {
        const PluginBoolCase& c = kMcpEntryCases[i];
        Report(IsMcpEntry(c.in) == c.expect, "IsMcpEntry", c.in);
    }

    // ---- 3) StripMcpSuffix（真身 item[:-4]） -------------------------------
    for (int i = 0; i < kStripMcpCaseCount; ++i) {
        const PluginStrCase2& c = kStripMcpCases[i];
        const std::string got = StripMcpSuffix(c.in);
        Report(got == c.expect, "StripMcpSuffix",
               std::string(c.in) + " -> " + got + " (want " + c.expect + ")");
    }

    // ---- 4) DirPluginInnerInit（真身 os.path.join(item, item, '__init__.py')）
    for (int i = 0; i < kDirInnerInitCaseCount; ++i) {
        const PluginStrCase2& c = kDirInnerInitCases[i];
        const std::string got = DirPluginInnerInit(c.in);
        Report(got == c.expect, "DirPluginInnerInit",
               std::string(c.in) + " -> " + got + " (want " + c.expect + ")");
    }

    // ---- 5) SortNames（真身 sorted(os.listdir(...))） ----------------------
    for (int i = 0; i < kSortCaseCount; ++i) {
        const PluginSortCase& c = kSortCases[i];
        std::vector<std::string> got = c.in;
        SortNames(got);
        Report(got == c.expect, "SortNames",
               std::string(c.name) + " got=" + Join(got) + " want=" + Join(c.expect));
    }

    // ---- 6) DiffChanged（真身 _scan_changes 逐轮真跑） ---------------------
    for (int i = 0; i < kScanCaseCount; ++i) {
        const PluginScanCase& c = kScanCases[i];
        std::map<std::string, long long> known;                  // 跨轮 mtime 表
        const std::set<std::string> loaded(c.loaded.begin(), c.loaded.end());

        for (size_t r = 0; r < c.rounds.size(); ++r) {
            const PluginScanRound& round = c.rounds[r];
            std::vector<std::pair<std::string, long long> > files;
            for (size_t f = 0; f < round.files.size(); ++f) {
                files.push_back(std::make_pair(std::string(round.files[f].path),
                                               round.files[f].mtime));
            }
            std::vector<std::string> got = DiffChanged(kPluginScriptsDir, files, known, loaded);
            std::sort(got.begin(), got.end());
            std::vector<std::string> want = round.expect;
            std::sort(want.begin(), want.end());
            Report(got == want, "DiffChanged",
                   std::string(c.name) + " round " + std::to_string((long long)r) +
                   " got=" + Join(got) + " want=" + Join(want));
        }
    }

    std::printf("\nRESULT: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
