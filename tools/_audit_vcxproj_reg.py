#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
vcxproj 登记一致性守门器（第 76 轮新增）。

## 背景（它为什么存在）

本工程有**两条构建通道**，源文件收集方式**截然不同**：

  * `application/application.vcxproj`（VS 主通道）—— **显式登记制**：
    每个 .cpp/.h 都必须在文件里列一行，**不列就不编**。
  * `application/CMakeLists.txt`（CMake 次通道）—— `file(GLOB_RECURSE *.cpp CONFIGURE_DEPENDS)`：
    **自动收录**，无需登记。

⇒ 两边行为不一致时，「漏登记」**只在 VS 构建暴露**，而所有验证通道
（守门器是静态分析、`tools/*_test.sh` 与 `tools/CMakeLists.txt` 自己列源文件）
**都不经过 vcxproj** ⇒ 缺陷可以长期潜伏。

第 76 轮实测：M48 的 `Packets/BlockNbtBuilder.cpp`（590 行，`namespace blocknbt` 的全部实现）
**未登记**，而 `Core/NeoLib.cpp` 调用 `blocknbt::BuildFromJson` 等 6 个外部符号；
`BlockNbtBuilder.h` 里 0 个 inline ⇒ 实现在 .cpp ⇒ **VS 构建必然 LNK2019 未解析外部符号**。
同期还查出 `GameControl.cpp` / `SetBlockPackets.cpp` 两个历史漏登记（include-only 聚合 TU）。

## 判据

  A. **正向（.cpp）**：`application/**` 下每个 .cpp 必须登记为 `<ClCompile>`。
     白名单 = `platform/`（Linux 专用，由 cmake/FindPrebuiltDeps.cmake 处理，VS 不编）→ 只 WARN。
  B. **正向（.h）**：每个 .h 必须登记为 `<ClInclude>`（.h 不直接编，但漏了会丢 IDE 索引与可读性）。
  C. **反向**：vcxproj 里每条登记**必须能在磁盘找到** ⇒ 否则是 stale 引用
     （源文件已删但工程还引用 ⇒ VS 报 `Cannot find source file` / `MSB3202`）。
  D. **两文件一致**：`vcxproj` 与 `vcxproj.filters` 的条目集合必须**相等**。
  E. **Filter 已声明**：filters 里每个 `<Filter>X</Filter>` 的 X 必须在 `<Filter Include="X">`
     声明区里存在，否则 VS 加载工程时报「找不到筛选器」。
  F. **结构级（ET 树，命名空间无关）**：带 Include 的 item 元素必须**直接位于 ItemGroup 下**、
     子元素只能是 `<Filter>`、无重复条目。**XML 良构 ≠ MSBuild schema 合法** ——
     第 76 轮实测：`_reg_vcxproj.py` 旧版把新条目插进宿主元素内部，嵌套形态
     `ET.parse` 照样通过（良构），但 VS 拒载：`无法识别元素 <ClCompile> 中的特性"Include"`。
     行级正则也测不出 ⇒ 必须用树形父子断言。

## 自检 + 阳性对照（--selftest）

造一个临时工程，注入 8 类已知缺陷（A/B/C/D/E/F 各一 + 白名单），逐一确认能报/不报。
自检不过 ⇒ 本检查器的结论一律不可信。
"""
import os
import re
import sys
import tempfile
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

SKIP_DIR_PARTS = {
    "include", "out", "x64", "Program", ".vs", "__pycache__",
    "build", "obj", "Release", "Debug",
}
# VS 通道刻意不编的平台专用源（各自有专门构建处理）
CPP_WHITELIST_PREFIX = ("platform/",)

CLCOMPILE_RE = re.compile(r'<ClCompile Include="([^"]+)"')
CLINCLUDE_RE = re.compile(r'<ClInclude Include="([^"]+)"')
FILTER_USE_RE = re.compile(r'<Filter>([^<]+)</Filter>')
FILTER_DEF_RE = re.compile(r'<Filter Include="([^"]+)"')

ITEM_TAGS = {"ClCompile", "ClInclude", "None", "Text", "ResourceCompile", "CustomBuild", "Midl"}


def check_structure(path, label):
    """F 判据：MSBuild schema 级结构断言（ET 树、命名空间无关）。

    vcxproj 有默认命名空间（xmlns=...msbuild...）、filters 通常没有 ⇒ 不能用
    findall("ItemGroup")（对 vcxproj 会静默匹配 0 条 = 空集假绿），必须遍历树比 localname。
    无 Include 属性的 <ClCompile>（ItemDefinitionGroup 下的编译选项定义）不是条目，跳过。
    """
    fails = []
    try:
        root = ET.parse(path).getroot()
    except ET.ParseError as e:
        return ["F %s 无法解析（XML 不良构）: %s" % (label, e)]
    seen = {}

    def local(t):
        return t.rsplit("}", 1)[-1]

    def walk(el, parent):
        lt = local(el.tag)
        if lt in ITEM_TAGS and el.get("Include") is not None:
            inc = el.get("Include")
            if parent != "ItemGroup":
                fails.append("F %s: <%s Include=\"%s\"> 直接位于 <%s> 下（VS 拒载）" % (label, lt, inc, parent))
            for ch in el:
                if local(ch.tag) != "Filter":
                    fails.append("F %s: <%s Include=\"%s\"> 含非法子元素 <%s>" % (label, lt, inc, local(ch.tag)))
            key = (lt, inc)
            if key in seen:
                fails.append("F %s: 重复条目 %s \"%s\"" % (label, lt, inc))
            seen[key] = 1
        for ch in el:
            walk(ch, lt)

    walk(root, "#root")
    return fails


def iter_files(app):
    for dirpath, dirnames, filenames in os.walk(app):
        rel = os.path.relpath(dirpath, app)
        parts = set() if rel == "." else set(rel.replace("\\", "/").split("/"))
        if parts & SKIP_DIR_PARTS:
            dirnames[:] = []
            continue
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIR_PARTS]
        for fn in filenames:
            if fn.endswith((".cpp", ".h")):
                yield os.path.relpath(os.path.join(dirpath, fn), app).replace("\\", "/")


def parse_entries(path, rx):
    with open(path, "r", encoding="utf-8-sig", errors="replace") as f:
        return set(m.replace("/", "\\") for m in rx.findall(f.read()))


def check(root):
    """返回 (fails, warns)。root 下应有 application/ 子目录。"""
    app = os.path.join(root, "application")
    proj = os.path.join(app, "application.vcxproj")
    filt = proj + ".filters"
    fails, warns = [], []
    if not os.path.isfile(proj):
        return ["缺少 %s" % proj], []

    reg_cpp = parse_entries(proj, CLCOMPILE_RE)
    reg_hdr = parse_entries(proj, CLINCLUDE_RE)
    reg_all = reg_cpp | reg_hdr

    disk_cpp, disk_hdr = [], []
    for rel in sorted(iter_files(app)):
        (disk_cpp if rel.endswith(".cpp") else disk_hdr).append(rel)

    # A / B：正向 —— 磁盘上有、登记里没有
    for rel in disk_cpp:
        if rel.replace("/", "\\") in reg_cpp:
            continue
        if rel.startswith(CPP_WHITELIST_PREFIX):
            warns.append("WARN(auto-skip) 未登记但属平台白名单: %s（确认确为跨平台专用）" % rel)
        else:
            fails.append("A 漏登记 .cpp: %s（VS 不编它 ⇒ 若被引用则 LNK2019）" % rel)
    for rel in disk_hdr:
        if rel.replace("/", "\\") not in reg_hdr:
            fails.append("B 漏登记 .h: %s" % rel)

    # C：反向 —— 登记里有、磁盘上没有（stale 引用）
    for entry in sorted(reg_all):
        if not os.path.isfile(os.path.join(app, entry)):
            fails.append("C stale 引用: %s（文件不存在，VS 会 Cannot find source file）" % entry)

    # D：vcxproj 与 filters 条目集合一致
    if os.path.isfile(filt):
        f_cpp = parse_entries(filt, CLCOMPILE_RE)
        f_hdr = parse_entries(filt, CLINCLUDE_RE)
        for only, where in ((reg_cpp - f_cpp, "vcxproj 有、filters 无"), (f_cpp - reg_cpp, "filters 有、vcxproj 无")):
            for e in sorted(only):
                fails.append("D 两文件不一致(ClCompile, %s): %s" % (where, e))
        for only, where in ((reg_hdr - f_hdr, "vcxproj 有、filters 无"), (f_hdr - reg_hdr, "filters 有、vcxproj 无")):
            for e in sorted(only):
                fails.append("D 两文件不一致(ClInclude, %s): %s" % (where, e))

        # E：filters 用到的 Filter 必须已声明
        with open(filt, "r", encoding="utf-8-sig", errors="replace") as f:
            ftext = f.read()
        declared = set(FILTER_DEF_RE.findall(ftext))
        used = set(FILTER_USE_RE.findall(ftext))
        for u in sorted(used - declared):
            fails.append("E filters 引用了未声明的 Filter: %s" % u)
    else:
        fails.append("D 缺少 %s" % filt)

    # F：结构级（两个文件都查 —— 嵌套/非法子元素/重复条目）
    fails.extend(check_structure(proj, "vcxproj"))
    if os.path.isfile(filt):
        fails.extend(check_structure(filt, "filters"))

    return fails, warns


def _write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def selftest():
    """造临时工程，注入已知缺陷，逐一确认判据能报/不报。"""
    tmp = tempfile.mkdtemp(prefix="vcxproj_reg_selftest_")
    try:
        app = os.path.join(tmp, "application")
        os.makedirs(os.path.join(app, "Packets"), exist_ok=True)
        os.makedirs(os.path.join(app, "platform"), exist_ok=True)
        # 磁盘上的源文件（每个判据留一个代表，互不重叠）
        for rel in ("Packets\\Good.cpp",      # 登记齐 + filters 齐        -> 不报
                    "Packets\\Good.h",        # 同上                        -> 不报
                    "Packets\\NoRegCpp.cpp",  # 未登记 .cpp                 -> A
                    "Packets\\NoRegHdr.h",    # 未登记 .h                   -> B
                    "Packets\\OnlyProj.h",    # vcxproj 有、filters 无      -> D
                    "Packets\\NoFilterDecl.h"):  # filters 用未声明 Filter  -> E
            _write(os.path.join(app, rel), "// x\n")
        _write(os.path.join(app, "platform\\LinuxOnly.cpp"), "// x\n")

        # vcxproj：Orphan.h 登记但磁盘没有 -> C；Good.h 登记两次 -> F 重复
        proj = (
            '<?xml version="1.0" encoding="utf-8"?>\n<Project>\n'
            '  <ItemGroup>\n'
            '    <ClCompile Include="Packets\\Good.cpp" />\n'
            '    <ClInclude Include="Packets\\Good.h" />\n'
            '    <ClInclude Include="Packets\\Good.h" />\n'
            '    <ClInclude Include="Packets\\OnlyProj.h" />\n'
            '    <ClInclude Include="Packets\\NoFilterDecl.h" />\n'
            '    <ClInclude Include="Packets\\Orphan.h" />\n'
            '  </ItemGroup>\n</Project>\n'
        )
        # filters：缺 OnlyProj.h（D）；NoFilterDecl.h 用未声明的 Filter（E）；
        #          NestedBad.cpp 被嵌进 NestedHost.cpp 元素内部（F —— XML 良构但 schema 违规）
        filt = (
            '<?xml version="1.0" encoding="utf-8"?>\n<Project>\n'
            '  <ItemGroup>\n'
            '    <Filter Include="头文件\\packet" />\n'
            '  </ItemGroup>\n'
            '  <ItemGroup>\n'
            '    <ClCompile Include="Packets\\Good.cpp">\n      <Filter>头文件\\packet</Filter>\n    </ClCompile>\n'
            '    <ClCompile Include="Packets\\NestedHost.cpp">\n'
            '    <ClCompile Include="Packets\\NestedBad.cpp">\n      <Filter>头文件\\packet</Filter>\n    </ClCompile>\n'
            '      <Filter>头文件\\packet</Filter>\n    </ClCompile>\n'
            '    <ClInclude Include="Packets\\Good.h">\n      <Filter>头文件\\packet</Filter>\n    </ClInclude>\n'
            '    <ClInclude Include="Packets\\Orphan.h">\n      <Filter>头文件\\packet</Filter>\n    </ClInclude>\n'
            '    <ClInclude Include="Packets\\NoFilterDecl.h">\n      <Filter>不存在的筛选器</Filter>\n    </ClInclude>\n'
            '  </ItemGroup>\n</Project>\n'
        )
        _write(os.path.join(app, "application.vcxproj"), proj)
        _write(os.path.join(app, "application.vcxproj.filters"), filt)

        fails, warns = check(tmp)
        blob = "\n".join(fails)

        # ⚠ A/B/WARN 的路径来自 iter_files（正斜杠）；C/D 的路径来自 vcxproj（反斜杠）。
        checks = [
            ("A: 未登记 .cpp 被报", "A 漏登记 .cpp: Packets/NoRegCpp.cpp" in blob),
            ("B: 未登记 .h 被报", "B 漏登记 .h: Packets/NoRegHdr.h" in blob),
            ("C: stale 引用被报", "C stale 引用: Packets\\Orphan.h" in blob),
            ("D: vcxproj/filters 不一致被报",
             "D 两文件不一致(ClInclude" in blob and "OnlyProj.h" in blob),
            ("E: 未声明 Filter 被报", "E filters 引用了未声明的 Filter: 不存在的筛选器" in blob),
            ("F: 嵌套 item 被报（VS 拒载形态）",
             "F filters: <ClCompile Include=\"Packets\\NestedBad.cpp\"> 含非法子元素 <Filter>" in blob
             or "F filters: <ClCompile Include=\"Packets\\NestedBad.cpp\"> 直接位于 <ClCompile> 下" in blob),
            ("F: 重复条目被报", "F vcxproj: 重复条目 ClInclude \"Packets\\Good.h\"" in blob),
            ("platform 白名单只 WARN 不 FAIL",
             any("platform/LinuxOnly.cpp" in w for w in warns) and "LinuxOnly" not in blob),
            ("健全文件不误报", "Good.cpp" not in blob.replace("重复条目 ClInclude \"Packets\\Good.h\"", "") and "Good.h" not in blob.replace("重复条目 ClInclude \"Packets\\Good.h\"", "")),
        ]
        ok = True
        for name, passed in checks:
            print("  selftest %s: %s" % ("PASS" if passed else "FAIL", name))
            ok = ok and passed
        return ok
    finally:
        for dirpath, dirnames, filenames in os.walk(tmp, topdown=False):
            for fn in filenames:
                os.remove(os.path.join(dirpath, fn))
            os.rmdir(dirpath)


def main():
    if "--selftest" in sys.argv:
        ok = selftest()
        print("SELFTEST", "OK" if ok else "FAILED")
        return 0 if ok else 1

    fails, warns = check(ROOT)
    for f in fails:
        print("FAIL " + f)
    for w in warns:
        print("     " + w)
    print("vcxproj 登记一致性: FAIL=%d WARN=%d" % (len(fails), len(warns)))
    print("FAIL" if fails else "PASS")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
