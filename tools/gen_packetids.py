# -*- coding: utf-8 -*-
"""从 PacketBase.h（+ 协议 JSON）生成 `tooldelta_framework/constants.py` 的 PacketIDS 表。

背景（判据）：`constants.py` 原有的 PacketIDS 有 489 条、最大 ID 500，与
`tools/minecraft-data_1.21.120_protocol.json` 的名字-值一致率只有 **17%**
（例：它认为 `IDChangeDimension=69`，而 1.21.120 的 `change_dimension` 是 **61**；
`IDLevelChunk=66` 而 `level_chunk` 是 **58**）⇒ 该表来自旧协议版本，按它发的包会**发错包**。
`application/Packets/PacketBase.h`（工程自己的表，225 条）与同一 JSON 的一致率是 **99%** ⇒
以它为权威来源。

生成口径（取并集，既正确又完整）：
  1. PacketBase.h 的 `#define IDXxx N` 全收（保留工程内拼写；含网易扩展包）
  2. JSON `mcpe_packet` 映射的每个名字转成 `ID + CamelCase` 补进来（不覆盖已有同名项）
     —— 这些名字就是 PacketBase.h 缺的那些（如 `set_hud`/`award_achievement`/313..331）
  3. 按 ID 升序、同 ID 按名字排序输出

用法：
    python tools/gen_packetids.py            # 打印统计 + 写回 constants.py
    python tools/gen_packetids.py --check    # 只比对，不写回（CI/自检用）

为防误改，写回前会把旧表存到 docs/PacketIDS_旧表存档.md（工程无 VCS）。
"""

import io
import json
import os
import re
import sys
from collections import OrderedDict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEADER = os.path.join(ROOT, "application", "Packets", "PacketBase.h")
PROTO = os.path.join(ROOT, "tools", "minecraft-data_1.21.120_protocol.json")
CONSTANTS = os.path.join(ROOT, "tooldelta_framework", "constants.py")
ARCHIVE = os.path.join(ROOT, "docs", "PacketIDS_旧表存档.md")

RE_DEFINE = re.compile(r"^#define\s+(ID\w+)\s+(\d+)", re.M)
RE_CLASS = re.compile(r"(class PacketIDS\(_IntEnumMixin, int\):\n)(.*?)(\n\nclass )", re.S)

GEN_NOTE = """    # ------------------------------------------------------------------
    # 本表由 tools/gen_packetids.py 生成，来源：
    #   application/Packets/PacketBase.h（与 1.21.120 协议 JSON 一致率 99%）
    #   + tools/minecraft-data_1.21.120_protocol.json 的 mcpe_packet 映射
    # 旧表（489 条、一致率仅 17%）已存档于 docs/PacketIDS_旧表存档.md。
    # ⚠ 不要手工编辑；改 ID 请改 PacketBase.h 后重跑生成脚本。
    # ------------------------------------------------------------------
"""


def camel(json_name):
    return "ID" + "".join(p[:1].upper() + p[1:] for p in json_name.split("_"))


def load():
    h = io.open(HEADER, encoding="utf-8", errors="replace").read()
    from_h = [(n, int(v)) for n, v in RE_DEFINE.findall(h)]
    d = json.load(io.open(PROTO, encoding="utf-8"))
    mp = d["types"]["mcpe_packet"][1][0]["type"][1]["mappings"]
    from_j = [(int(k), v) for k, v in mp.items()]
    return from_h, from_j


def build(from_h, from_j):
    merged = OrderedDict()          # name -> id
    for n, v in from_h:
        merged.setdefault(n, v)     # 1) 工程内拼写优先
    added = []
    for i, jn in from_j:            # 2) JSON 名字补缺
        n = camel(jn)
        if n not in merged:
            merged[n] = i
            added.append((n, i, jn))
    return merged, added


def render(merged):
    rows = sorted(merged.items(), key=lambda kv: (kv[1], kv[0]))
    lines = [GEN_NOTE]
    for n, v in rows:
        lines.append("    %s = %d\n" % (n, v))
    return "".join(lines)


def main():
    check = "--check" in sys.argv
    from_h, from_j = load()
    merged, added = build(from_h, from_j)
    src = io.open(CONSTANTS, encoding="utf-8").read()
    m = RE_CLASS.search(src)
    if not m:
        print("!! 未能在 constants.py 中定位 PacketIDS 类（判据失效，中止）")
        return 1
    old_body = m.group(2)
    old = dict((n, int(v)) for n, v in
               re.findall(r"^\s+(ID\w+)\s*=\s*(\d+)\s*$", old_body, re.M))

    shared = set(old) & set(merged)
    fixed = [n for n in shared if old[n] != merged[n]]
    dropped = sorted(set(old) - set(merged))
    new_names = sorted(set(merged) - set(old))

    print("PacketBase.h 条目 %d；JSON 映射 %d" % (len(from_h), len(from_j)))
    print("生成表条目 %d（其中由 JSON 补入 %d 条）" % (len(merged), len(added)))
    print("与旧表对比：共有 %d / 值修正 %d / 旧表独有的名字 %d（将移除）/ 新增名字 %d"
          % (len(shared), len(fixed), len(dropped), len(new_names)))
    print("修正样例：%s" % ", ".join("%s %d->%d" % (n, old[n], merged[n]) for n in fixed[:6]))
    print("新增样例：%s" % ", ".join(new_names[:8]))
    if len(merged) < 200:
        print("!! 自检失败：生成表不足 200 条，判据可能失效")
        return 1
    if not fixed:
        print("!! 自检警告：没有任何值被修正，怀疑解析没生效")

    if check:
        print("(--check：未写回)")
        return 0

    # 存档旧表（工程无 VCS，先留证再改）
    arch = ["# PacketIDS 旧表存档（被 gen_packetids.py 替换前）", "",
            "> 生成时间点：见 docs 目录；判据：与 1.21.120 协议 JSON 的名字-值一致率仅 17%，",
            "> 共 %d 条、最大 ID %d。新表见 `tooldelta_framework/constants.py`。" % (len(old), max(old.values()) if old else 0),
            "", "| 名字 | 旧值 |", "|---|---|"]
    for n in sorted(old, key=lambda k: (old[k], k)):
        arch.append("| %s | %d |" % (n, old[n]))
    io.open(ARCHIVE, "w", encoding="utf-8", newline="\n").write("\n".join(arch) + "\n")
    print("旧表已存档 -> %s" % os.path.relpath(ARCHIVE, ROOT))

    new_src = src[:m.start(2)] + render(merged) + src[m.end(2):]
    io.open(CONSTANTS, "w", encoding="utf-8", newline="\n").write(new_src)
    print("已写回 -> %s" % os.path.relpath(CONSTANTS, ROOT))
    return 0


if __name__ == "__main__":
    sys.exit(main())
