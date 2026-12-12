# -*- coding: utf-8 -*-
"""把漏登记的源文件补进 application.vcxproj / .filters（一次性修缮脚本，可重复运行=幂等）。

背景：`application.vcxproj` 是**显式登记制**（VS 主构建通道），而 `application/CMakeLists.txt`
用 `GLOB_RECURSE`（CMake 次通道自动收录）⇒ 两边行为不一致时，**漏登记只在 VS 构建暴露**
（`BlockNbtBuilder.cpp` 未登记 ⇒ `NeoLib.cpp` 对 `blocknbt::*` 全部 undefined external）。
本脚本按字母序插入，已存在则跳过（幂等）。
"""
import io
import os
import re
import sys
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

NEW_CPP = [
    "Packets\\BlockNbtBuilder.cpp",
    "Packets\\GameControl.cpp",
    "Packets\\SetBlockPackets.cpp",
]
NEW_HDR_PACKETS = [
    "Packets\\AddPlayerTail.h",
    "Packets\\BlobMissParse.h",
    "Packets\\BlockNbtBuilder.h",
    "Packets\\ClientStatePackets.h",
    "Packets\\EntityMetadata.h",
    "Packets\\NetworkNbtReader.h",
    "Packets\\ProtocolWrite.h",
    "Packets\\SetActorData.h",
    "Packets\\SubChunkCodec.h",
]
NEW_HDR_ROOT = [
    "BlobMissParse.h",
    "BlockNbtBuilder.h",
    "ClientStatePackets.h",
    "EntityMetadata.h",
    "InventoryTransaction.h",
    "NetworkNbtReader.h",
    "SetActorData.h",
    "SubChunkCodec.h",
]

FILTER_CPP = "头文件\\packet\\packets"
FILTER_PKT = "头文件\\packet"
FILTER_ROOT = "头文件\\根Shim"


def load(path):
    raw = io.open(path, "rb").read()
    bom = raw[:3] == b"\xef\xbb\xbf"
    return raw.decode("utf-8-sig").split("\n"), bom


def save(path, lines, bom):
    txt = "\n".join(lines)
    data = (b"\xef\xbb\xbf" if bom else b"") + txt.encode("utf-8")
    io.open(path, "wb").write(data)


def insert_sorted(lines, rx, name, block):
    """把 block（list[str]）按 name 的字母序插进共享 rx 模式的条目组里。已存在则跳过。

    ⚠️ 2026-10-01 修复：filters 条目是**3 行块**（开标签 / <Filter> / 闭合）。
    旧版追加分支 `lines[hits[-1][0] + 1]` 把新块插在「组内最后一个开标签的后一行」
    —— 那是宿主元素**内部**（<Filter> 子行）⇒ 嵌套，XML 良构但 MSBuild schema 拒载
    （VS 报「无法识别元素 <ClCompile> 中的特性 Include」）。
    现在必须以**块边界**为锚：第一分支插在锚点开标签行之前（块外，安全），
    追加分支插在最后一个元素**闭合行之后**。
    """
    hits = [(i, rx.search(l).group(1)) for i, l in enumerate(lines) if rx.search(l)]
    if not hits:
        raise SystemExit("锚点组为空: %s" % rx.pattern)
    names = [h[1] for h in hits]
    if name in names:
        return False
    for i, cur in hits:
        if cur > name:
            lines[i:i] = block
            return True
    pos = item_block_end(lines, hits[-1][0])
    lines[pos:pos] = block
    return True


def item_block_end(lines, i):
    """从条目起始行 i（开标签或自闭合行）返回该元素块**结束后**的行号（插入锚点）。"""
    if lines[i].rstrip().endswith("/>"):
        return i + 1
    j = i
    while j < len(lines) and not re.match(r"\s*</[A-Za-z][\w.-]*>\s*$", lines[j]):
        j += 1
    if j >= len(lines):
        raise SystemExit("锚点 %d 行的元素未找到闭合标签" % i)
    return j + 1


def one_line(kind, name):
    return ['    <%s Include="%s" />' % (kind, name)]


def three_line(kind, name, filt):
    return ['    <%s Include="%s">' % (kind, name),
            '      <Filter>%s</Filter>' % filt,
            '    </%s>' % kind]


PAIR_RE = re.compile(
    r'<Cl(?:Compile|Include) Include="([^"]+)">\s*<Filter>([^<]+)</Filter>')


def pairs_of(filt_text):
    return dict(PAIR_RE.findall(filt_text))


def infer_filter(pairs, entry, default="头文件\\packet"):
    """按「同目录多数」推断 Filter 值（filters 的 ItemGroup 是跨目录按名字混排的）。"""
    d = entry.rsplit("\\", 1)[0] if "\\" in entry else ""
    cnt = {}
    for k, v in pairs.items():
        kd = k.rsplit("\\", 1)[0] if "\\" in k else ""
        if kd == d:
            cnt[v] = cnt.get(v, 0) + 1
    if cnt:
        return max(cnt.items(), key=lambda kv: kv[1])[0]
    return default


def sync_filters(filt_path):
    """把 vcxproj 里所有条目同步进 filters（补齐缺失项 + 补齐未声明的 Filter）。幂等。"""
    proj_path = filt_path[:-len(".filters")]
    p_text = io.open(proj_path, "rb").read().decode("utf-8-sig")
    lines, bom = load(filt_path)
    f_text = "\n".join(lines)
    pairs = pairs_of(f_text)

    added = 0
    for kind, rx_proj in (("ClCompile", re.compile(r'<ClCompile Include="([^"]+)"')),
                          ("ClInclude", re.compile(r'<ClInclude Include="([^"]+)"'))):
        rx_filt = re.compile(r'<%s Include="([^"]+\.(?:cpp|h))">' % kind)
        for entry in rx_proj.findall(p_text):
            if entry in pairs:
                continue
            flt = infer_filter(pairs, entry)
            if insert_sorted(lines, rx_filt, entry, three_line(kind, entry, flt)):
                pairs[entry] = flt
                added += 1

    # Filter 声明补齐：filters 用到的 Filter 必须在声明区有 <Filter Include="...">
    f_text = "\n".join(lines)
    declared = set(re.findall(r'<Filter Include="([^"]+)"', f_text))
    used = set(re.findall(r'<Filter>([^<]+)</Filter>', f_text))
    for miss in sorted(used - declared):
        ends = []
        for i, l in enumerate(lines):
            if '<Filter Include="' in l:
                j = i
                while j < len(lines) and "</Filter>" not in lines[j]:
                    j += 1
                ends.append(j)
        if not ends:
            raise SystemExit("找不到 Filter 声明区")
        lines[ends[-1] + 1: ends[-1] + 1] = [
            '    <Filter Include="%s">' % miss,
            '      <UniqueIdentifier>{%s}</UniqueIdentifier>' % uuid.uuid4(),
            '    </Filter>',
        ]
        added += 1

    if added:
        save(filt_path, lines, bom)
    return added


def main():
    proj = os.path.join(ROOT, "application", "application.vcxproj")
    filt = os.path.join(ROOT, "application", "application.vcxproj.filters")

    # fail-fast：两文件结构必须健康（无嵌套 item / 无非法子元素 / 无重复）。
    # 原因：PAIR_RE 只认「开标签紧跟 Filter」，嵌套损坏形态对它不可见 ⇒ sync 会判定
    # 「缺失」再插一次，造成二次污染。结构坏了先修文件，再谈登记。
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from _audit_vcxproj_reg import check_structure
    for path, label in ((proj, "vcxproj"), (filt, "filters")):
        problems = check_structure(path, label)
        if problems:
            for p in problems:
                print("结构损坏，拒绝运行: " + p)
            raise SystemExit(1)

    # ---------- vcxproj ----------
    lines, bom = load(proj)
    rx_cpp = re.compile(r'<ClCompile Include="(Packets\\[^"]+\.cpp)" />')
    rx_hdr_p = re.compile(r'<ClInclude Include="(Packets\\[^"]+\.h)" />')
    rx_hdr_r = re.compile(r'<ClInclude Include="([^"\\/]+\.h)" />')
    n = 0
    for x in NEW_CPP:
        n += insert_sorted(lines, rx_cpp, x, one_line("ClCompile", x))
    for x in NEW_HDR_PACKETS:
        n += insert_sorted(lines, rx_hdr_p, x, one_line("ClInclude", x))
    for x in NEW_HDR_ROOT:
        n += insert_sorted(lines, rx_hdr_r, x, one_line("ClInclude", x))
    save(proj, lines, bom)
    print("vcxproj 新增 %d 条" % n)

    # ---------- filters ----------
    lines, bom = load(filt)
    rx_cpp = re.compile(r'<ClCompile Include="(Packets\\[^"]+\.cpp)">')
    rx_hdr_p = re.compile(r'<ClInclude Include="(Packets\\[^"]+\.h)">')
    rx_hdr_r = re.compile(r'<ClInclude Include="([^"\\/]+\.h)">')
    n = 0
    for x in NEW_CPP:
        n += insert_sorted(lines, rx_cpp, x, three_line("ClCompile", x, FILTER_CPP))
    for x in NEW_HDR_PACKETS:
        n += insert_sorted(lines, rx_hdr_p, x, three_line("ClInclude", x, FILTER_PKT))
    for x in NEW_HDR_ROOT:
        n += insert_sorted(lines, rx_hdr_r, x, three_line("ClInclude", x, FILTER_ROOT))
    save(filt, lines, bom)
    print("filters 新增 %d 条" % n)

    # ---------- 第三阶段：filters 与 vcxproj 全量同步 ----------
    print("filters 同步补齐 %d 条" % sync_filters(filt))


if __name__ == "__main__":
    main()
