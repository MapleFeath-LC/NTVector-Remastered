# -*- coding: utf-8 -*-
"""PacketBase.h 的 ID 宏表 与 协议 JSON 的 mcpe_packet 映射表 交叉校验。

JSON 路径：tools/minecraft-data_1.21.120_protocol.json
  types.mcpe_packet = ["container", [{name:"name", type:["mapper",{type:"varint", mappings:{"1":"login",...}}]}]]
"""
import json
import os
import re

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))


def norm(s):
    return re.sub(r"[^a-z0-9]", "", s.lower())


def main():
    d = json.load(open(os.path.join(ROOT, "tools", "minecraft-data_1.21.120_protocol.json"),
                       encoding="utf-8"))["types"]
    mp = d["mcpe_packet"][1][0]["type"][1]["mappings"]
    by_id = {int(k): v for k, v in mp.items()}
    print("协议 JSON 包数: %d   最大 ID: %d" % (len(by_id), max(by_id)))

    pb = open(os.path.join(ROOT, "application", "Packets", "PacketBase.h"), encoding="utf-8").read()
    ours = {}
    for m in re.finditer(r"#define\s+(ID\w+)\s+(\d+)", pb):
        ours[m.group(1)] = int(m.group(2))
    print("PacketBase.h ID 宏数: %d   最大 ID: %d" % (len(ours), max(ours.values())))

    no_json = [(n, v) for n, v in sorted(ours.items(), key=lambda x: x[1]) if v not in by_id]
    print("\n== A. 我方有宏、JSON 里该 ID 不存在 ==")
    for n, v in no_json:
        print("   ID %-4d %s" % (v, n))
    print("   小计 %d" % len(no_json))

    name_bad = []
    for n, v in sorted(ours.items(), key=lambda x: x[1]):
        if v not in by_id:
            continue
        a = norm(n[2:].replace("Actor", "Entity").replace("SubChunk", "Subchunk"))
        b = norm(by_id[v])
        if a not in b and b not in a:
            name_bad.append((v, n, by_id[v]))
    print("\n== B. 号相同但名字对不上（需人判语义是否漂移） ==")
    for v, n, j in name_bad:
        print("   ID %-4d %-38s JSON=%s" % (v, n, j))
    print("   小计 %d" % len(name_bad))

    lost = [i for i in by_id if i not in set(ours.values())]
    print("\n== C. JSON 有、我方 ID 宏表里缺失的号 ==")
    print("   " + ", ".join("%d(%s)" % (i, by_id[i]) for i in sorted(lost)))

    print("\n== D. 关键包 ID 抽样核对 ==")
    for i in (113, 162, 308, 70, 7, 119, 58, 136, 129, 184, 144):
        print("   ID %-4d JSON=%-42s 我方=%s" % (
            i, by_id.get(i, "(无)"),
            next((k for k, v in ours.items() if v == i), "(无)")))


if __name__ == "__main__":
    main()
