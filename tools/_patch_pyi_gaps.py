#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""以 _audit_pyapi.py 的 B 类输出为唯一权威口径，把缺失声明补进对应 .pyi。

流程：
  1. 调 `python tools/_audit_pyapi.py`，解析 `[mod]` 段里的 `-- B 实现未声明 (N): a, b, ...`
  2. 对每个 mod，用 C 源里的 `// name(args) -> ret` 注释签名补全参数注解
  3. 插入到 .pyi 末尾的自动生成区块（幂等：已有的行不重复插）
"""
import io
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PY = sys.executable or "python"
MARK = "# ---- auto-generated: C-side functions not hand-declared (see _gen_pyi_gaps.py) ----"

ALL_SRC = []
for dp, _dn, fn in os.walk(os.path.join(ROOT, "application")):
    for f in fn:
        if f.endswith((".cpp", ".h", ".cc")):
            ALL_SRC.append(os.path.join(dp, f))

RE_CMT = re.compile(r"^//\s*([a-zA-Z_]\w*)\s*\(([^)]*)\)\s*(?:->\s*([^\n（(]+))?")
RE_ENTRY_SIG = re.compile(r'\{\s*"([^"]+)"\s*,\s*\(PyCFunction\)[^,]+,\s*[^,]+,\s*"([^"]*)"')


def load(p):
    return io.open(p, encoding="utf-8", errors="replace").read()


def collect_sigs():
    """name -> (args, ret) 优先 C 注释；否则 PyMethodDef 第 4 字段。"""
    sigs = {}
    tables = {}
    for p in ALL_SRC:
        src = re.sub(r"/\*.*?\*/", "", load(p), flags=re.S)
        for line in src.splitlines():
            m = RE_CMT.match(line.strip())
            if m:
                sigs.setdefault(m.group(1), (m.group(2).strip(), (m.group(3) or "").strip()))
        for m in RE_ENTRY_SIG.finditer(src):
            tables.setdefault(m.group(1), m.group(2).strip())
    return sigs, tables


def stub_path_of(mod):
    p = os.path.join(ROOT, "application", "PythonAPI", "Stubs", mod + ".pyi")
    return p if os.path.exists(p) else None


def build_line(name, sigs, tables):
    if name in sigs:
        args, ret = sigs[name]
        arglist = ", ".join((a.strip().split()[0].lstrip("*") or "arg") + ": Any"
                            for a in args.split(",") if a.strip()) if args else ""
        note = ("-> %s" % ret) if ret else "-> Any"
        return "def %s(%s) -> Any: ...  # %s" % (name, arglist, note)
    if name in tables:
        return "def %s(*args: Any, **kwargs: Any) -> Any: ...  # %s" % (name, tables[name])
    return "def %s(*args: Any, **kwargs: Any) -> Any: ..." % name


def main():
    out = subprocess.run([PY, os.path.join(ROOT, "tools", "_audit_pyapi.py")],
                         capture_output=True, text=True, encoding="utf-8", errors="replace").stdout
    cur = None
    gaps = {}
    for line in out.splitlines():
        m = re.match(r"\[(\w+)\]\s", line.strip())
        if m:
            cur = m.group(1)
            continue
        m = re.search(r"B 实现未声明 \(\d+\):\s*(.+)$", line)
        if m and cur:
            names = [x.strip() for x in m.group(1).split(",") if x.strip()]
            gaps.setdefault(cur, []).extend(names)

    sigs, tables = collect_sigs()
    total = 0
    for mod, names in sorted(gaps.items()):
        p = stub_path_of(mod)
        if not p:
            print("!! 无 stub：%s (%d)" % (mod, len(names))); continue
        stub = load(p)
        have = set(re.findall(r"^\s*(?:async\s+)?def\s+([a-zA-Z_]\w*)", stub, re.M))
        # dunder（__len__ / __repr__ 等）属于**类方法**，必须以类内 def 声明，
        # 绝不能作为模块级函数自动插入（否则 .pyi 语义错误）。
        # 本脚本只处理模块级函数；dunder 需人工/单独放进对应 class 体（见 nbt.pyi 的 Tag）。
        skipped_dunder = [n for n in names if n.startswith("__") and n.endswith("__")]
        add = [n for n in names
               if n not in have and not (n.startswith("__") and n.endswith("__"))]
        if skipped_dunder:
            print("[%s] 跳过 dunder（须放类内）：%s" % (mod, ", ".join(sorted(set(skipped_dunder)))))
        if not add:
            print("[%s] 已齐全（%d 条已声明）" % (mod, len(names))); continue
        block = [MARK]
        for n in add:
            block.append(build_line(n, sigs, tables))
        block.append("")
        if MARK in stub:
            stub = stub.split(MARK)[0].rstrip() + "\n\n" + "\n".join(block)
        else:
            stub = stub.rstrip() + "\n\n" + "\n".join(block)
        io.open(p, "w", encoding="utf-8", newline="\n").write(stub)
        print("[%s] 补入 %d 条 -> %s" % (mod, len(add), os.path.relpath(p, ROOT)))
        total += len(add)
    print("合计补入：%d 条" % total)


if __name__ == "__main__":
    main()
