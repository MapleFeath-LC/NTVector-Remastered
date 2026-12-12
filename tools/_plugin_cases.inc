// 自动生成，请勿手改 —— 由 tools/_gen_plugin_cases.py 从真身 init.py 派生
// 真身：E:/source_code/Vector_312/Launcher/Vector-Android-Launcher/source/init.py
#pragma once
#include <string>
#include <vector>

struct PluginStrCase { const char* in; const char* expect; };
static const PluginStrCase kFileToPluginCases[] = {
    { "E:/vd/scripts/a.py", "a" },
    { "E:/vd/scripts/a.mcp", "a" },
    { "E:/vd/scripts/pkg/a.py", "pkg" },
    { "E:/vd/scripts/pkg/sub/a.py", "pkg" },
    { "E:/vd/scripts/a.txt", "" },
    { "E:/vd/scripts/a", "" },
    { "E:/vd/scripts/.py", "" },
    { "E:/vd/scripts/.mcp", "" },
    { "E:/vd/scripts/pkg", "" },
    { "E:/vd/scripts/a.MCP", "" },
    { "E:/vd/scripts/a.PY", "" },
    { "E:/vd/scripts/pkg.pkg/a.py", "pkg.pkg" },
    { "E:/vd/scripts/x.mcp/", "x" },
    { "E:/vd/scripts/  a.py", "  a" },
};
static const int kFileToPluginCaseCount = (int)(sizeof(kFileToPluginCases)/sizeof(kFileToPluginCases[0]));

struct PluginBoolCase { const char* in; bool expect; };
static const PluginBoolCase kMcpEntryCases[] = {
    { "x.mcp", true },
    { "x.mcp2", false },
    { "mcp", false },
    { ".mcp", true },
    { "a/b.mcp", true },
    { "x.MCP", false },
    { "x.mcp.bak", false },
};
static const int kMcpEntryCaseCount = (int)(sizeof(kMcpEntryCases)/sizeof(kMcpEntryCases[0]));

struct PluginStrCase2 { const char* in; const char* expect; };
static const PluginStrCase2 kStripMcpCases[] = {
    { "x.mcp", "x" },
    { ".mcp", "" },
    { "a", "" },
    { "aa.mcp", "aa" },
};
static const int kStripMcpCaseCount = (int)(sizeof(kStripMcpCases)/sizeof(kStripMcpCases[0]));

static const PluginStrCase2 kDirInnerInitCases[] = {
    { "mod", "mod/mod/__init__.py" },
    { "tooldelta_framework", "tooldelta_framework/tooldelta_framework/__init__.py" },
};
static const int kDirInnerInitCaseCount = (int)(sizeof(kDirInnerInitCases)/sizeof(kDirInnerInitCases[0]));

struct PluginSortCase { const char* name; std::vector<std::string> in; std::vector<std::string> expect; };
static const PluginSortCase kSortCases[] = {
    { "sort_00", { "b.py", "a.py", "c.py" }, { "a.py", "b.py", "c.py" } },
    { "sort_01", { "Z.py", "a.py", "B.py" }, { "B.py", "Z.py", "a.py" } },
    { "sort_02", { "a10.py", "a9.py", "a1.py" }, { "a1.py", "a10.py", "a9.py" } },
    { "sort_03", { "_x.py", "-x.py", "0x.py" }, { "-x.py", "0x.py", "_x.py" } },
    { "sort_04", { "中.py", "a.py", "z.py" }, { "a.py", "z.py", "中.py" } },
    { "sort_05", { "pkg", "pkg2", "pkgA", "pkg_a" }, { "pkg", "pkg2", "pkgA", "pkg_a" } },
    { "sort_06", { "a.mcp", "a.py", "a" }, { "a", "a.mcp", "a.py" } },
};
static const int kSortCaseCount = (int)(sizeof(kSortCases)/sizeof(kSortCases[0]));

struct PluginScanFile { const char* path; long long mtime; };
struct PluginScanRound { std::vector<PluginScanFile> files; std::vector<std::string> expect; };
struct PluginScanCase { const char* name; std::vector<std::string> loaded; std::vector<PluginScanRound> rounds; };
static const PluginScanCase kScanCases[] = {
    { "first_scan_no_change", { "a" }, {
        { { {"E:/vd/scripts/a.py", 100LL} }, {} },
    } },
    { "second_scan_changed", { "a" }, {
        { { {"E:/vd/scripts/a.py", 100LL} }, {} },
        { { {"E:/vd/scripts/a.py", 200LL} }, { "a" } },
    } },
    { "changed_not_loaded", { "a" }, {
        { { {"E:/vd/scripts/b.py", 100LL} }, {} },
        { { {"E:/vd/scripts/b.py", 200LL} }, {} },
    } },
    { "subdir_maps_to_pkg", { "pkg" }, {
        { { {"E:/vd/scripts/pkg/a.py", 100LL} }, {} },
        { { {"E:/vd/scripts/pkg/a.py", 200LL} }, { "pkg" } },
    } },
    { "deep_subdir_maps_to_pkg", { "pkg" }, {
        { { {"E:/vd/scripts/pkg/sub/a.py", 100LL} }, {} },
        { { {"E:/vd/scripts/pkg/sub/a.py", 200LL} }, { "pkg" } },
    } },
    { "mcp_file_changed", { "mod" }, {
        { { {"E:/vd/scripts/mod.mcp", 100LL} }, {} },
        { { {"E:/vd/scripts/mod.mcp", 200LL} }, { "mod" } },
    } },
    { "non_watched_ignored", { "a" }, {
        { { {"E:/vd/scripts/a.txt", 100LL} }, {} },
        { { {"E:/vd/scripts/a.txt", 200LL} }, {} },
    } },
    { "dedup_same_plugin", { "a" }, {
        { { {"E:/vd/scripts/a.py", 100LL}, {"E:/vd/scripts/a.mcp", 100LL} }, {} },
        { { {"E:/vd/scripts/a.py", 200LL}, {"E:/vd/scripts/a.mcp", 200LL} }, { "a" } },
    } },
    { "unchanged_mtime", { "a" }, {
        { { {"E:/vd/scripts/a.py", 100LL} }, {} },
        { { {"E:/vd/scripts/a.py", 100LL} }, {} },
    } },
    { "multi_plugins_only_changed", { "a", "b" }, {
        { { {"E:/vd/scripts/a.py", 100LL}, {"E:/vd/scripts/b.py", 100LL} }, {} },
        { { {"E:/vd/scripts/a.py", 200LL}, {"E:/vd/scripts/b.py", 100LL} }, { "a" } },
    } },
    { "mixed_loaded_and_unloaded", { "a" }, {
        { { {"E:/vd/scripts/a.py", 100LL}, {"E:/vd/scripts/b.py", 100LL} }, {} },
        { { {"E:/vd/scripts/a.py", 200LL}, {"E:/vd/scripts/b.py", 300LL} }, { "a" } },
    } },
    { "loaded_but_other_suffix", { "a" }, {
        { { {"E:/vd/scripts/a.json", 100LL} }, {} },
        { { {"E:/vd/scripts/a.json", 200LL} }, {} },
    } },
    { "third_round_changed", { "a" }, {
        { { {"E:/vd/scripts/a.py", 100LL} }, {} },
        { { {"E:/vd/scripts/a.py", 100LL} }, {} },
        { { {"E:/vd/scripts/a.py", 250LL} }, { "a" } },
    } },
    { "dir_plugin_multi_files", { "pkg" }, {
        { { {"E:/vd/scripts/pkg/pkg/__init__.py", 100LL}, {"E:/vd/scripts/pkg/pkg/util.py", 100LL} }, {} },
        { { {"E:/vd/scripts/pkg/pkg/__init__.py", 100LL}, {"E:/vd/scripts/pkg/pkg/util.py", 200LL} }, { "pkg" } },
    } },
    { "empty_file_set", { "a" }, {
        { {}, {} },
        { {}, {} },
    } },
};
static const int kScanCaseCount = (int)(sizeof(kScanCases)/sizeof(kScanCases[0]));

static const char* kPluginScriptsDir = "E:/vd/scripts";
