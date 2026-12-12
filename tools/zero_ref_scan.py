# -*- coding: utf-8 -*-
"""全库「零引用成员函数」扫描器（**报告型，不是守门器**）。

定位说明：本脚本**故意**不使用 `_audit_` 前缀 —— 因为本工程已确立的硬规则是
**「零引用 ≠ 死代码」**（判「是否已实现」看引用计数，判「是否可删」看是否承重编号，
两件事必须分开，见 `.workbuddy/memory/04_协议与线格式.md` E18.5）。
把「零引用」做成 FAIL 判据会与这条规则直接冲突（大量故意保留的公开 API /
编号占位会被误伤）。因此本脚本**只输出候选清单**，由人工逐条裁决。

判据
  candidate = 「`application/**/*.h` 中形如 `    Ret Name(args);` 的类内成员函数声明」
              且该标识符在 `application/ + tools/ + scripts/` 全语料中的 token 计数 <= 1。
保守性（只会漏报，不会误报）
  同名局部变量 / 参数 / 注释里的提及都会抬高计数 ⇒ 真「零引用」必被计数 1 捕获；
  反过来，计数 > 1 也可能只是「只在注释里被提到」，故**候选仍需人工看一眼**。

自检（`--selftest`）
  ① 注入一个确定零引用的成员函数 ⇒ 必须被报出；
  ② 注入一个确定有引用的成员函数 ⇒ 必须不被报出。
  没有这两条，「0 条」与「正则写错导致一条都没匹配上」无法区分。

用法
    python tools/zero_ref_scan.py              # 正式扫描（打印候选）
    python tools/zero_ref_scan.py --selftest   # 自检
"""
import os
import re
import sys
import collections

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXCL = {"include", "third_party", "build", "x64", ".vs", "out"}

FLOOR = 300      # 声明数下限：低于它说明扫描面塌陷（正则失效/目录挪走）

SELF = os.path.abspath(__file__)   # 扫描器自身：绝不把自己计入语料，理由见 sources()
_OVERRIDE = {}   # rel -> 文本（自检注入用）


def sources(sub, exts):
    base = os.path.join(ROOT, sub)
    if not os.path.isdir(base):
        return
    for dp, dn, fn in os.walk(base):
        dn[:] = [d for d in dn if d not in EXCL]
        for f in fn:
            if os.path.splitext(f)[1] not in exts:
                continue
            p = os.path.join(dp, f)
            # ⚠ 必须排除自身：本脚本位于 tools/（在语料面内），而 `--selftest` 的注入文本里
            #   带着探针名 `__ProbeZeroRefFn` 字面量 ⇒ 若不排除，计数会从 1 虚高到 2，
            #   使「注入零引用函数必须被报出」这条自检**假红**（第 72 轮实测踩过）。
            if os.path.abspath(p) == SELF:
                continue
            yield p


def read(p):
    rel = os.path.relpath(p, ROOT).replace(os.sep, "/")
    if rel in _OVERRIDE:
        return _OVERRIDE[rel]
    with open(p, encoding="utf-8", errors="replace") as fh:
        return fh.read()


# 类内成员函数**声明**（分号结尾）；行首缩进 >= 4 空格
RE_DECL = re.compile(
    r"^\s{4,}(?:[\w:]+(?:<[^;{}]*>)?[\s&*]+)+([A-Za-z_]\w*)\s*\([^;{]*\)\s*(?:const)?\s*;")
RE_SKIP = re.compile(
    r"^(if|for|while|switch|return|else|catch|assert|sizeof|static_assert|"
    r"throw|delete|new|using|typedef|friend|template|operator|~)$")


def build_counter():
    c = collections.Counter()
    for sub in ("application", "tools", "scripts"):
        for p in sources(sub, (".h", ".hpp", ".cpp", ".cc", ".py", ".pyi")):
            c.update(re.findall(r"[A-Za-z_]\w*", read(p)))
    return c


def collect(counter):
    cands, total = [], 0
    for p in sources("application", (".h",)):
        rel = os.path.relpath(p, ROOT).replace(os.sep, "/")
        for i, ln in enumerate(read(p).split("\n"), 1):
            if ln.lstrip().startswith("//"):
                continue
            m = RE_DECL.match(ln)
            if not m:
                continue
            name = m.group(1)
            if RE_SKIP.match(name):
                continue
            total += 1
            if counter[name] <= 1:
                cands.append((rel, i, name))
    return cands, total


def main():
    cands, total = collect(build_counter())
    print("全库「零引用成员函数」扫描：声明数 = %d | 候选 = %d 条" % (total, len(cands)))
    if total < FLOOR:
        print("  [WARN][FLOOR] 声明数 %d < 下限 %d —— 扫描面可能塌陷（判据请复核）"
              % (total, FLOOR))
    for rel, i, n in cands:
        print("  %-56s L%-5d %s" % (rel, i, n))
    print("提示：零引用 != 死代码。候选需人工判「是否承重编号 / 是否公开 API」。")
    return 0


def selftest():
    global _OVERRIDE
    base = next(iter(sources("application", (".h",))), None)
    if base is None:
        print("自检失败：application/ 下找不到任何 .h")
        return 1
    rel = os.path.relpath(base, ROOT).replace(os.sep, "/")
    with open(base, encoding="utf-8", errors="replace") as fh:
        orig = fh.read()
    ok = tot = 0

    _OVERRIDE = {rel: orig + "\nclass __ProbeCls {\npublic:\n    int __ProbeZeroRefFn(int a);\n};\n"}
    got, _ = collect(build_counter())
    hit = any(n == "__ProbeZeroRefFn" for _, _, n in got)
    tot += 1
    ok += hit
    print("  %s 注入零引用成员函数 -> 必须报出    got=%s" % ("OK " if hit else "!! ", hit))

    _OVERRIDE = {rel: orig
                 + "\nclass __ProbeCls2 {\npublic:\n    int __ProbeUsedFn(int a);\n};\n"
                 + "inline int __probe_caller(__ProbeCls2& o){ return o.__ProbeUsedFn(1); }\n"}
    got, _ = collect(build_counter())
    hit = any(n == "__ProbeUsedFn" for _, _, n in got)
    tot += 1
    ok += (not hit)
    print("  %s 注入有引用成员函数 -> 必须不报出  got=%s" % ("OK " if not hit else "!! ", hit))

    _OVERRIDE = {}
    print("自检：%d/%d 通过" % (ok, tot))
    return 0 if ok == tot else 1


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
