# -*- coding: utf-8 -*-
"""从真身 init.py 逐字抽取「插件生命周期」逻辑，产出 C++ 对照用例表。

期望值来源（**禁手写**）：
  * `_file_to_plugin`  —— 从真身源 AST 切片后 exec，逐条真跑。
  * `_scan_changes`     —— 从真身源 AST 切片后 exec；把 `os` 换成 FakeOs
                           （walk / path.getmtime 全部由用例数据驱动），
                           使真身的**判定逻辑**在无文件系统的情况下真实执行。
                           真身维护的 `_file_mtimes` / `_loaded_plugins` /
                           `SCRIPTS_DIR` / `_log` 以全局名注入。
  * `endswith('.mcp')` / `item[:-4]` / `os.path.join(item, item, '__init__.py')`
                        —— 真身 `load_all_plugins` 内联表达式的 Python 语义真跑。
  * `sorted(listdir)`   —— 真身就是 Python 内建 `sorted`，直接真跑。

输出：tools/_plugin_cases.inc（C++ 可直接 #include 的字面量表）。
"""

import ast
import os
import sys

INIT_PY = r"E:/source_code/Vector_312/Launcher/Vector-Android-Launcher/source/init.py"

# 会话内固定的假 SCRIPTS_DIR（正斜杠，规避 Windows 反斜杠转义噪声）
SCRIPTS_DIR = "E:/vd/scripts"


def die(msg):
    sys.stderr.write("FATAL: %s\n" % msg)
    raise SystemExit(1)


def extract_func(src, name):
    """按函数名从真身源里逐字切出 def 块（含 def 行）。"""
    tree = ast.parse(src)
    for node in tree.body:
        if isinstance(node, ast.FunctionDef) and node.name == name:
            seg = ast.get_source_segment(src, node)
            if not seg:
                die("empty source segment for %s" % name)
            return seg
    die("function not found in init.py: %s" % name)


# ---------------------------------------------------------------------------
# 沙箱：让真身 `_scan_changes` 在「数据驱动」的假 os 上真跑
# ---------------------------------------------------------------------------
class _FakePath(object):
    def __init__(self, mtimes):
        self._mt = mtimes

    def getmtime(self, fp):
        if fp not in self._mt:
            raise OSError("no such file: %s" % fp)
        return self._mt[fp]

    @staticmethod
    def exists(_p):
        return True            # 调用方用例只在「目录存在」的前提下构造

    @staticmethod
    def relpath(a, b):
        # 归一为正斜杠域：真 os.path.relpath 在 Windows 上返回 'pkg\\a.py'，
        # 会让「同一文件」在轮次之间出现两种写法，掩盖真正的判定逻辑。
        return os.path.relpath(a.replace("\\", "/"), b.replace("\\", "/")).replace("\\", "/")

    @staticmethod
    def join(*parts):
        # 同上：真 os.path.join 在 Windows 上引入 '\\'，此处一律用 '/'
        return "/".join(p.replace("\\", "/").rstrip("/") for p in parts if p != "")


class _FakeOs(object):
    """只提供 `_scan_changes` 真正用到的四个入口。"""

    def __init__(self, files, mtimes):
        self.path = _FakePath(mtimes)
        self._files = list(files)

    def walk(self, _root):
        # 按父目录分组，产出与真 os.walk 同形状的 (dirpath, dirnames, filenames)
        groups = {}
        for fp in self._files:
            d = os.path.dirname(fp).replace("\\", "/")
            groups.setdefault(d, []).append(os.path.basename(fp))
        for d in sorted(groups):
            yield (d, [], groups[d])


class Scanner(object):
    """装载真身 `_scan_changes` + `_file_to_plugin`，按用例逐轮真跑。"""

    def __init__(self):
        with open(INIT_PY, "r", encoding="utf-8") as f:
            self.src = f.read()
        self.scan_src = extract_func(self.src, "_scan_changes")
        self.ftp_src = extract_func(self.src, "_file_to_plugin")

    def build_ns(self, files, mtimes, loaded):
        ns = {
            "os": _FakeOs(files, mtimes),
            "SCRIPTS_DIR": SCRIPTS_DIR,
            "_file_mtimes": {},
            "_loaded_plugins": list(loaded),
            "_log": lambda *a, **k: None,
            "LOG_INFO": 1,
            "LOG_WARN": 2,
            "LOG_ERROR": 4,
        }
        return ns

    def run_case(self, loaded, rounds):
        """rounds = [ [ (rel_path, mtime), ... ], ... ]；返回每轮的 changed 集合（已排序）。"""
        # 真身 `_file_mtimes` 按**绝对路径**为键 ⇒ 这里把 rel 拼成绝对（正斜杠域）
        abs_rounds = [[(SCRIPTS_DIR + "/" + rel, mt) for rel, mt in r] for r in rounds]
        # ⚠ mtime 必须**按轮**保存：同一个文件在不同轮可以有不同的 mtime，
        #   用一张全局表会让后轮的值覆盖前轮，判定退化成「从未变化」。
        round_mtimes = [dict(af) for af in abs_rounds]

        all_files = []
        for af in abs_rounds:
            for ap, _ in af:
                if ap not in all_files:
                    all_files.append(ap)

        ns = self.build_ns(all_files, round_mtimes[0] if round_mtimes else {}, loaded)
        # `_scan_changes` 会调用同模块级的 `_file_to_plugin`，必须一起注入到**同一个** globals，
        # 否则真身会抛 NameError（而不是给出错误答案）。
        exec(compile(self.ftp_src, "<file_to_plugin>", "exec"), ns)
        exec(compile(self.scan_src, "<scan_changes>", "exec"), ns)
        scan_changes = ns["_scan_changes"]

        out = []
        for i, af in enumerate(abs_rounds):
            # 每轮只让 walk 看到「本轮存在」的文件、只回本轮的 mtime
            ns["os"] = _FakeOs([p for p, _ in af], round_mtimes[i])
            out.append(sorted(scan_changes()))
        return out

    def file_to_plugin(self, rel):
        # 真身 `_file_to_plugin` 依赖 `os.path.relpath` 与模块级 `SCRIPTS_DIR`；
        # 用与 IO 注入同款的正斜杠 `path`，保证两侧路径域一致。
        ns = {"os": type("_Os", (), {"path": _FakePath({})})(), "SCRIPTS_DIR": SCRIPTS_DIR}
        exec(compile(self.ftp_src, "<file_to_plugin>", "exec"), ns)
        return ns["_file_to_plugin"](SCRIPTS_DIR + "/" + rel)


# ---------------------------------------------------------------------------
# 用例定义
# ---------------------------------------------------------------------------
def _c(name, loaded, rounds):
    return {"name": name, "loaded": loaded, "rounds": rounds}


SCAN_CASES = [
    # 1) 首次扫描只填表，永不报变更
    _c("first_scan_no_change", ["a"], [
        [("a.py", 100.0)],
    ]),
    # 2) 二次扫描 mtime 变 ⇒ 报变更
    _c("second_scan_changed", ["a"], [
        [("a.py", 100.0)],
        [("a.py", 200.0)],
    ]),
    # 3) mtime 变但插件未加载 ⇒ 不报
    _c("changed_not_loaded", ["a"], [
        [("b.py", 100.0)],
        [("b.py", 200.0)],
    ]),
    # 4) 子目录文件归属首段目录名
    _c("subdir_maps_to_pkg", ["pkg"], [
        [("pkg/a.py", 100.0)],
        [("pkg/a.py", 200.0)],
    ]),
    # 5) 深层子目录同样只取首段
    _c("deep_subdir_maps_to_pkg", ["pkg"], [
        [("pkg/sub/a.py", 100.0)],
        [("pkg/sub/a.py", 200.0)],
    ]),
    # 6) .mcp 形态
    _c("mcp_file_changed", ["mod"], [
        [("mod.mcp", 100.0)],
        [("mod.mcp", 200.0)],
    ]),
    # 7) 非 .py/.mcp 不参与监视
    _c("non_watched_ignored", ["a"], [
        [("a.txt", 100.0)],
        [("a.txt", 200.0)],
    ]),
    # 8) 同一插件的两个文件都变 ⇒ 去重为一个
    _c("dedup_same_plugin", ["a"], [
        [("a.py", 100.0), ("a.mcp", 100.0)],
        [("a.py", 200.0), ("a.mcp", 200.0)],
    ]),
    # 9) mtime 未变 ⇒ 不报
    _c("unchanged_mtime", ["a"], [
        [("a.py", 100.0)],
        [("a.py", 100.0)],
    ]),
    # 10) 多插件里只报变更的那个
    _c("multi_plugins_only_changed", ["a", "b"], [
        [("a.py", 100.0), ("b.py", 100.0)],
        [("a.py", 200.0), ("b.py", 100.0)],
    ]),
    # 11) 一个变、一个未加载 ⇒ 只报已加载且变更的
    _c("mixed_loaded_and_unloaded", ["a"], [
        [("a.py", 100.0), ("b.py", 100.0)],
        [("a.py", 200.0), ("b.py", 300.0)],
    ]),
    # 12) 已加载插件对应的**无关文件**变更不报（没有 .py/.mcp 后缀）
    _c("loaded_but_other_suffix", ["a"], [
        [("a.json", 100.0)],
        [("a.json", 200.0)],
    ]),
    # 13) 三轮：第三轮才变
    _c("third_round_changed", ["a"], [
        [("a.py", 100.0)],
        [("a.py", 100.0)],
        [("a.py", 250.0)],
    ]),
    # 14) 目录形态插件的多文件（pkg/__init__.py 与 pkg/util.py 同属 pkg）
    _c("dir_plugin_multi_files", ["pkg"], [
        [("pkg/pkg/__init__.py", 100.0), ("pkg/pkg/util.py", 100.0)],
        [("pkg/pkg/__init__.py", 100.0), ("pkg/pkg/util.py", 200.0)],
    ]),
    # 15) 空文件集（目录不存在/无匹配文件）
    _c("empty_file_set", ["a"], [
        [],
        [],
    ]),
]

FILE_TO_PLUGIN_CASES = [
    "a.py",
    "a.mcp",
    "pkg/a.py",
    "pkg/sub/a.py",
    "a.txt",
    "a",
    ".py",
    ".mcp",
    "pkg",
    "a.MCP",
    "a.PY",
    "pkg.pkg/a.py",
    "x.mcp/",
    "  a.py",
]

MCP_ENTRY_CASES = ["x.mcp", "x.mcp2", "mcp", ".mcp", "a/b.mcp", "x.MCP", "x.mcp.bak"]

SORT_CASES = [
    ["b.py", "a.py", "c.py"],
    ["Z.py", "a.py", "B.py"],                # 码点序：大写在小写前
    ["a10.py", "a9.py", "a1.py"],            # 字典序不是自然序
    ["_x.py", "-x.py", "0x.py"],             # '-' < '0' < '_'
    ["\u4e2d.py", "a.py", "z.py"],           # 非 ASCII 走 UTF-8 字节序
    ["pkg", "pkg2", "pkgA", "pkg_a"],
    ["a.mcp", "a.py", "a"],
]

# 真身是 `os.path.join(item_path, item, '__init__.py')`，分隔符**平台相关**；
# 但它的用途只是喂给 `os.path.exists` 判存在性，分隔符不影响语义。
# 逻辑层要求跨平台确定性 ⇒ 期望值归一到正斜杠域（与 kScanCases 的路径域一致）。
DIR_INNER_INIT_CASES = ["mod", "tooldelta_framework"]

STRIP_MCP_CASES = [("x.mcp", "x"), (".mcp", ""), ("a", ""), ("aa.mcp", "aa")]


# ---------------------------------------------------------------------------
# C++ 字面量输出
# ---------------------------------------------------------------------------
def cstr(s):
    out = ['"']
    for ch in s:
        if ch == '\\':
            out.append('\\\\')
        elif ch == '"':
            out.append('\\"')
        elif ch == '\n':
            out.append('\\n')
        elif ch == '\t':
            out.append('\\t')
        elif ord(ch) < 0x20:
            out.append('\\x%02x' % ord(ch))
        else:
            out.append(ch)
    out.append('"')
    return ''.join(out)


def fmt_list(items):
    if not items:
        return "{}"
    return "{ " + ", ".join(cstr(x) for x in items) + " }"


def main():
    scanner = Scanner()

    lines = []
    lines.append("// 自动生成，请勿手改 —— 由 tools/_gen_plugin_cases.py 从真身 init.py 派生")
    lines.append("// 真身：%s" % INIT_PY)
    lines.append("#pragma once")
    lines.append("#include <string>")
    lines.append("#include <vector>")
    lines.append("")

    # ---- _file_to_plugin ----
    lines.append("struct PluginStrCase { const char* in; const char* expect; };")
    # in 存**绝对路径**：真身 `_file_to_plugin(filepath)` 收的就是 os.walk 给的绝对路径
    #（内部再做 relpath）。驱动侧同样先 RelPath 折算，两边口径才一致。
    lines.append("static const PluginStrCase kFileToPluginCases[] = {")
    for rel in FILE_TO_PLUGIN_CASES:
        got = scanner.file_to_plugin(rel)
        if got is None:
            got = ""
        lines.append("    { %s, %s }," % (cstr(SCRIPTS_DIR + "/" + rel), cstr(got)))
    lines.append("};")
    lines.append("static const int kFileToPluginCaseCount = (int)(sizeof(kFileToPluginCases)/sizeof(kFileToPluginCases[0]));")
    lines.append("")

    # ---- IsMcpEntry / StripMcpSuffix / DirPluginInnerInit（真身内联表达式的 Python 真跑） ----
    lines.append("struct PluginBoolCase { const char* in; bool expect; };")
    lines.append("static const PluginBoolCase kMcpEntryCases[] = {")
    for item in MCP_ENTRY_CASES:
        lines.append("    { %s, %s }," % (cstr(item), "true" if item.endswith(".mcp") else "false"))
    lines.append("};")
    lines.append("static const int kMcpEntryCaseCount = (int)(sizeof(kMcpEntryCases)/sizeof(kMcpEntryCases[0]));")
    lines.append("")

    lines.append("struct PluginStrCase2 { const char* in; const char* expect; };")
    lines.append("static const PluginStrCase2 kStripMcpCases[] = {")
    for item, _ in STRIP_MCP_CASES:
        lines.append("    { %s, %s }," % (cstr(item), cstr(item[:-4])))
    lines.append("};")
    lines.append("static const int kStripMcpCaseCount = (int)(sizeof(kStripMcpCases)/sizeof(kStripMcpCases[0]));")
    lines.append("")

    lines.append("static const PluginStrCase2 kDirInnerInitCases[] = {")
    for item in DIR_INNER_INIT_CASES:
        lines.append("    { %s, %s }," % (cstr(item), cstr(item + "/" + item + "/__init__.py")))
    lines.append("};")
    lines.append("static const int kDirInnerInitCaseCount = (int)(sizeof(kDirInnerInitCases)/sizeof(kDirInnerInitCases[0]));")
    lines.append("")

    # ---- SortNames ----
    lines.append("struct PluginSortCase { const char* name; std::vector<std::string> in; std::vector<std::string> expect; };")
    lines.append("static const PluginSortCase kSortCases[] = {")
    for i, names in enumerate(SORT_CASES):
        lines.append("    { %s, %s, %s }," % (
            cstr("sort_%02d" % i), fmt_list(names), fmt_list(sorted(names))))
    lines.append("};")
    lines.append("static const int kSortCaseCount = (int)(sizeof(kSortCases)/sizeof(kSortCases[0]));")
    lines.append("")

    # ---- _scan_changes ----
    lines.append("struct PluginScanFile { const char* path; long long mtime; };")
    lines.append("struct PluginScanRound { std::vector<PluginScanFile> files; std::vector<std::string> expect; };")
    lines.append("struct PluginScanCase { const char* name; std::vector<std::string> loaded; std::vector<PluginScanRound> rounds; };")
    lines.append("static const PluginScanCase kScanCases[] = {")
    for case in SCAN_CASES:
        expect_rounds = scanner.run_case(case["loaded"], case["rounds"])
        lines.append("    { %s, %s, {" % (cstr(case["name"]), fmt_list(case["loaded"])))
        for ri, r in enumerate(case["rounds"]):
            fparts = []
            for rel, mt in r:
                fparts.append("{%s, %dLL}" % (cstr(SCRIPTS_DIR + "/" + rel), int(mt)))
            files_lit = "{ " + ", ".join(fparts) + " }" if fparts else "{}"
            lines.append("        { %s, %s }," % (files_lit, fmt_list(expect_rounds[ri])))
        lines.append("    } },")
    lines.append("};")
    lines.append("static const int kScanCaseCount = (int)(sizeof(kScanCases)/sizeof(kScanCases[0]));")
    lines.append("")
    lines.append("static const char* kPluginScriptsDir = %s;" % cstr(SCRIPTS_DIR))
    lines.append("")

    sys.stdout.write("\n".join(lines))


if __name__ == "__main__":
    main()
