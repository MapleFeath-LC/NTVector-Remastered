# -*- coding: utf-8 -*-
"""包契约接线审计：ID 宏表 x 已实现包类 x 实际注册/发送点 三方交叉比对。

判据（全部从既有语料派生，不手写字面量）：
  A. 已实现包类但全库零代码引用（仅出现在 NeoLib 的包名 JSON 字符串里）=> 真·死代码；
  B. 有 ID 宏、既无包类也无接收回调注册 => 服务端会发而我方完全忽略；
  C. 已实现包类、有 ID 宏、但未注册接收回调 => 半接线（收得到却没人解）。

⚠ 必须先剥离字符串字面量与注释，否则 NeoLib.cpp 的包名表会把一切算成「已引用」。
"""
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "application")
ROOT = os.path.normpath(ROOT)


def read(p):
    with open(p, "rb") as f:
        return f.read().decode("utf-8", "replace")


def strip_code(t):
    """剥离字符串字面量、行注释、块注释。"""
    t = re.sub(r'"(?:[^"\\]|\\.)*"', '""', t)
    t = re.sub(r"//[^\n]*", "", t)
    t = re.sub(r"/\*.*?\*/", "", t, flags=re.S)
    return t


def main():
    pktdir = os.path.join(ROOT, "Packets")
    classes = {}
    for fn in sorted(os.listdir(pktdir)):
        if not fn.endswith(".h"):
            continue
        t = read(os.path.join(pktdir, fn))
        for m in re.finditer(r"class\s+(\w+)\s*:\s*public\s+PacketBase", t):
            classes[m.group(1)] = fn

    files = []
    for dp, dn, fns in os.walk(ROOT):
        parts = dp.replace("\\", "/").split("/")
        if "include" in parts or "out" in parts:
            continue
        for fn in fns:
            if fn.endswith((".cpp", ".h", ".cc")):
                files.append(os.path.join(dp, fn))
    assert files, "没有扫到任何源文件 —— 检查器本身有问题"

    root_shim = set()
    for fn in os.listdir(ROOT):
        if fn.endswith(".h"):
            t = read(os.path.join(ROOT, fn)).strip()
            if t.count("\n") <= 3 and "Packets/" in t:
                root_shim.add(fn)

    ci = read(os.path.join(ROOT, "Core/ClientInstance.h"))
    reg = set(re.findall(r"RegisterReceiveCallBack\((\w+)", ci))

    pb = read(os.path.join(ROOT, "Packets/PacketBase.h"))
    ids = {}
    for m in re.finditer(r"#define\s+(ID\w+)\s+(\d+)", pb):
        ids[m.group(1)] = int(m.group(2))

    code = {}
    for p in files:
        b = os.path.basename(p)
        if b in root_shim:
            continue
        code[p] = strip_code(read(p))

    # 包类 -> 它自己声明的 ID 宏
    cls_id = {}
    for c, f in classes.items():
        t = strip_code(read(os.path.join(pktdir, f)))
        m = re.search(r"\b(ID\w+)\b", t)
        if m:
            cls_id[c] = m.group(1)

    print("== 规模 ==")
    print("  源文件(去 include/out): %d" % len(code))
    print("  ID 宏: %d   已实现包类: %d   注册的接收回调: %d" % (len(ids), len(classes), len(reg)))
    print()

    dead = []
    for c in sorted(classes):
        hits = []
        for p, t in code.items():
            b = os.path.basename(p)
            if b in (c + ".h", c + ".cpp"):
                continue
            if re.search(r"\b" + re.escape(c) + r"\b", t):
                hits.append(b)
        if not hits:
            dead.append(c)

    print("== A. 已实现包类但全库零代码引用 ==")
    for c in dead:
        print("   %-38s %-28s %s" % (c, classes[c], cls_id.get(c, "-")))
    print("   小计 %d" % len(dead))
    print()

    half = []
    for c in sorted(classes):
        if c in dead:
            continue
        idm = cls_id.get(c)
        if idm and idm not in reg:
            half.append((idm, ids.get(idm, -1), c))

    print("== B. 已实现包类、有 ID 宏、但未注册接收回调（半接线） ==")
    for idm, num, c in sorted(half, key=lambda x: x[1]):
        tag = "入站" if "Server" not in idm else "出站"
        print("   ID %-4d %-40s %-38s %s" % (num, idm, c, tag))
    print("   小计 %d" % len(half))
    print()

    missing = []
    for idm, num in sorted(ids.items(), key=lambda x: x[1]):
        if idm in reg:
            continue
        if any(v == idm for v in cls_id.values()):
            continue
        missing.append((num, idm))

    print("== C. 既无包类也无接收回调（服务端会发、我方完全忽略） ==")
    for num, idm in missing:
        print("   ID %-4d %s" % (num, idm))
    print("   小计 %d" % len(missing))


if __name__ == "__main__":
    main()
