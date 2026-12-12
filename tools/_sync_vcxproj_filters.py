# -*- coding: utf-8 -*-
"""把 application.vcxproj / .filters 的登记同步一致。

做的事（幂等，可反复运行）：
  1. vcxproj 里有、filters 里没有的 ClCompile / ClInclude → 补进 filters；
  2. 源目录里存在、但 vcxproj 一个都没登记的 .h（仅限 SOURCE_DIRS 下）→ 补登 ClInclude；
  3. 补进来的条目按「源文件\\<目录>」「头文件\\<目录>」归组，缺分组声明就先建。

为什么要有这个脚本：`tools/_audit_vcxproj_reg.py` 的 D/B 两类判据就是查这两件事。
手工维护 500+ 条 XML 必然漂移（TanHost* / engine_query / py_cbrelay 这批新文件已经漂了）。
"""
import io
import os
import re
import sys
import uuid

PROJ = "application/application.vcxproj"
FILT = "application/application.vcxproj.filters"
APP_DIR = "application"

# 只扫描这些目录下的头文件（include/ 是第三方，不登记）
SCAN_DIRS = ["Core", "Network", "Packets", "Python", "PythonAPI", "NBT", "Crypto", "Manager",
             "Level", "Entity", "Platform", "Utils", "Plugins"]


def read_text(path):
    with io.open(path, "rb") as f:
        raw = f.read()
    bom = raw.startswith(b"\xef\xbb\xbf")
    if bom:
        raw = raw[3:]
    return raw.decode("utf-8", "replace"), bom


def write_text(path, text, bom):
    data = text.encode("utf-8")
    if bom:
        data = b"\xef\xbb\xbf" + data
    with io.open(path, "wb") as f:
        f.write(data)


def item_entries(text, tag):
    """返回 [include 路径]。同时接受 `<Tag Include="x" />` 与 `<Tag Include="x">…</Tag>` 两种形态
    —— filters 里的条目几乎全是后者，只认自闭合会把已有条目当成缺失，一跑就整表重复。"""
    pat = re.compile(r'<%s Include="([^"]+)"\s*(?:/>|>)' % tag)
    return [m.group(1) for m in pat.finditer(text)]


def ensure_header_registered(proj_text, rel_path):
    if '<ClInclude Include="%s"' % rel_path in proj_text:
        return proj_text
    # 插在最后一条 ClInclude 之���，保持同类相邻
    marks = list(re.finditer(r'    <ClInclude Include="[^"]+" />\r?\n', proj_text))
    if not marks:
        raise SystemExit("vcxproj 里找不到 <ClInclude /> 锚点")
    pos = marks[-1].end()
    return proj_text[:pos] + '    <ClInclude Include="%s" />\r\n' % rel_path + proj_text[pos:]


def group_for(rel_path, is_cpp):
    folder = rel_path.replace("/", "\\").rsplit("\\", 1)[0] if "\\" in rel_path.replace("/", "\\") else ""
    prefix = "源文件" if is_cpp else "头文件"
    return prefix + ("\\" + folder if folder else "")


def sync():
    proj, proj_bom = read_text(PROJ)
    filt, filt_bom = read_text(FILT)

    # ---- 1. 源目录里漏登记的头文件 ----
    added_h = []
    for d in SCAN_DIRS:
        full = os.path.join(APP_DIR, d)
        if not os.path.isdir(full):
            continue
        for name in sorted(os.listdir(full)):
            if not name.lower().endswith(".h"):
                continue
            rel = "%s\\%s" % (d, name)
            if rel.replace("\\", "/") in proj.replace("\\", "/"):
                continue
            proj = ensure_header_registered(proj, rel)
            added_h.append(rel)

    # ---- 2. filters 缺条目 ----
    filt_includes = set()
    for tag in ("ClCompile", "ClInclude"):
        for inc in item_entries(filt, tag):
            filt_includes.add(inc.replace("/", "\\"))

    proj_items = []
    for tag, is_cpp in (("ClCompile", True), ("ClInclude", False)):
        for inc in item_entries(proj, tag):
            norm = inc.replace("/", "\\")
            if norm not in filt_includes:
                proj_items.append((tag, norm, is_cpp))

    # ---- 3. 分组声明 ----
    existing_groups = set(re.findall(r'<Filter Include="([^"]+)"', filt))
    needed = sorted({group_for(rel, is_cpp) for _, rel, is_cpp in proj_items})
    new_groups = [g for g in needed if g not in existing_groups]
    if new_groups:
        decl = "".join(
            '    <Filter Include="%s">\r\n      <UniqueIdentifier>{%s}</UniqueIdentifier>\r\n    </Filter>\r\n'
            % (g, uuid.uuid4()) for g in new_groups)
        m = re.search(r'  </ItemGroup>\r?\n', filt)
        if not m:
            raise SystemExit("filters 里找不到首个 </ItemGroup> 锚点")
        filt = filt[:m.start()] + decl + filt[m.start():]

    # ---- 4. 条目 ----
    if proj_items:
        body = "".join(
            '    <%s Include="%s">\r\n      <Filter>%s</Filter>\r\n    </%s>\r\n'
            % (tag, rel, group_for(rel, is_cpp), tag) for tag, rel, is_cpp in proj_items)
        idx = filt.rfind("  </ItemGroup>")
        if idx < 0:
            raise SystemExit("filters 里找不到最后一个 </ItemGroup> 锚点")
        filt = filt[:idx] + body + filt[idx:]

    write_text(PROJ, proj, proj_bom)
    write_text(FILT, filt, filt_bom)

    print("补登头文件 %d 个：%s" % (len(added_h), ", ".join(added_h) if added_h else "-"))
    print("补登 filters 条目 %d 条；新建分组 %d 个：%s"
          % (len(proj_items), len(new_groups), ", ".join(new_groups) if new_groups else "-"))


if __name__ == "__main__":
    sync()
