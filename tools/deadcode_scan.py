#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
_audit_deadcode.py —— 死代码取证审计器（第 83 轮）

判据（与册 03 一致）：
  「是否已实现」看引用计数；「是否可删」看是否在链路上。
  本审计器只做**取证**，不自动删除 —— 删除必须人工按 checklist 执行。

三类目标：
  A 类：文件内 static 自由函数 —— 定义处之外在本文件零出现 => 死代码（内部链接，作用域封闭，判据可靠）
  B 类：文件内 static/匿名命名空间变量 —— 同上
  C 类：extern "C" / 导出 API —— 只登记引用计数，不判死（可能是对外 ABI 契约）

排除：
  - 第三方目录（include/ out/ x64/ third_party/ build*/）
  - 宏定义体、注释、字符串字面量中的同名出现不算「引用」

用法：
    python tools/_audit_deadcode.py [--dir application] [--json out.json]
退出码：0 = 无 A/B 类死代码；1 = 有（需人工处置）
"""
from __future__ import annotations

import argparse
import io
import json
import os
import re
import sys
from pathlib import Path

EXCLUDE_DIRS = {
    "include", "out", "x64", "third_party", "build", "build_tools",
    ".git", "__pycache__", ".workbuddy", "obj",
}
SKIP_FILES = {
    "stb_image.h", "stb_image_write.h", "httplib.h", "sysdep.h",
}

# static 自由函数：  static <type> <name>(   （排除 static 成员变量/类内声明）
RE_STATIC_FN = re.compile(
    r'^[ \t]*static\s+(?!.*\b(?:constexpr\s+)?(?:class|struct|union)\b)'
    r'[A-Za-z_][\w:<>,\*&\s]*?[\s\*&]([A-Za-z_]\w*)\s*\(',
    re.MULTILINE,
)
# 文件作用域变量： static <type> <name> = ... ;  或  static <type> <name>;
RE_STATIC_VAR = re.compile(
    r'^[ \t]*static\s+(?:const\s+|constexpr\s+|volatile\s+)*'
    r'[A-Za-z_][\w:<>,\*&\s]*?[\s\*&]([A-Za-z_]\w*)\s*(?:=[^;]*)?;',
    re.MULTILINE,
)
# 导出 API（extern "C" 块内 或 头里声明的裸 C 函数）
RE_EXPORT_FN = re.compile(
    r'^[A-Za-z_][\w:<>,\*&\s]*?[\s\*&]([A-Za-z_]\w*)\s*\([^;{]*\)\s*;',
    re.MULTILINE,
)

RE_LINE_COMMENT = re.compile(r'//.*$', re.MULTILINE)
RE_BLOCK_COMMENT = re.compile(r'/\*.*?\*/', re.DOTALL)
RE_STRING = re.compile(r'"(?:\\.|[^"\\])*"')

# ---- 假阳性排除规则（第 83 轮实测踩坑，勿删）----
# ① Python C 扩展模块入口 PyInit_<mod>：解释器**按名字** dlsym 查找，
#    源码里没有任何调用点，删了模块直接加载失败。
RE_PYINIT = re.compile(r'^PyInit_\w+$')
# ② Python 方法表 / getset 表里的回调：通过函数指针被 CPython 调用。
RE_PYCB = re.compile(r'^(?:py_[a-z0-9_]+|[A-Za-z]+_(?:new|init|dealloc|repr|str|get|set|setter|getter))$')


def is_false_positive_name(name: str) -> bool:
    """按名字排除「由运行时按名查找」的符号 —— 源码零调用 ≠ 死代码。"""
    if RE_PYINIT.match(name):
        return True
    if RE_PYCB.match(name):
        return True
    return False


def iter_class_body_spans(code: str):
    """返回 class/struct 体的 (start, end) 字符区间。

    类内 `static` 成员函数是**外部链接的公开 API**（如 Easy::split_jwt），
    不属于「文件内内部链接符号」；不排除会全量假阳性（第 83 轮实测 12 条）。
    """
    spans = []
    for m in re.finditer(
            r'\b(?:class|struct)\s+[A-Za-z_]\w*[^{;]*\{', code):
        depth = 1
        i = m.end()
        while i < len(code) and depth > 0:
            if code[i] == '{':
                depth += 1
            elif code[i] == '}':
                depth -= 1
            i += 1
        spans.append((m.end(), i))
    return spans


def in_any_span(pos: int, spans) -> bool:
    return any(s <= pos < e for s, e in spans)


def strip_comments_and_strings(text: str) -> str:
    """剥掉注释与字符串 —— 防止注释里的函数名被当成引用（册 03 硬规则）。"""
    text = RE_BLOCK_COMMENT.sub(' ', text)
    text = RE_LINE_COMMENT.sub('', text)
    text = RE_STRING.sub('""', text)
    return text


def iter_source_files(root: Path, exts=(".cpp", ".h")):
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if fn in SKIP_FILES:
                continue
            if fn.endswith(exts):
                yield Path(dirpath) / fn


def count_ident_occurrences(code: str, ident: str) -> int:
    """统计标识符作为**独立词**出现的次数。"""
    return len(re.findall(r'\b' + re.escape(ident) + r'\b', code))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default="application")
    ap.add_argument("--json", default="")
    ap.add_argument("--min-lines", type=int, default=0)
    args = ap.parse_args()

    root = Path(args.dir)
    if not root.exists():
        print(f"[FAIL] 目录不存在: {root}")
        return 2

    dead_static_fn: list[dict] = []
    dead_static_var: list[dict] = []
    exported: list[dict] = []

    files = sorted(iter_source_files(root))

    # ---- A/B 类：只扫 .cpp 的内部链接符号 ----
    # ⚠️ 关键判据（第 83 轮踩坑）：头文件里的 static/成员声明本来就是给别的 TU 用的，
    #    在「本文件内 occ=1」是**完全正常**的 —— 拿 .h 判死会全量假阳性。
    #    内部链接（static 自由函数 / 文件作用域 static 变量）只在 .cpp 里成立。
    for f in files:
        if f.name.endswith(".h"):
            continue
        try:
            raw = f.read_text(encoding="utf-8", errors="replace")
        except Exception:
            continue
        code = strip_comments_and_strings(raw)

        class_spans = iter_class_body_spans(code)

        for m in RE_STATIC_FN.finditer(code):
            name = m.group(1)
            # 排除控制关键字误命中
            if name in ("if", "for", "while", "switch", "return", "sizeof", "case"):
                continue
            if is_false_positive_name(name):
                continue
            if in_any_span(m.start(), class_spans):
                continue  # 类内 static 成员 —— 外部链接公开 API，不判死
            n = count_ident_occurrences(code, name)
            if n <= 1:  # 仅定义处
                line = code[:m.start()].count("\n") + 1
                dead_static_fn.append({
                    "file": str(f).replace("\\", "/"),
                    "line": line,
                    "name": name,
                    "occurrences": n,
                })

        for m in RE_STATIC_VAR.finditer(code):
            name = m.group(1)
            if name in ("if", "for", "while", "switch", "return", "sizeof", "case"):
                continue
            if is_false_positive_name(name):
                continue
            if in_any_span(m.start(), class_spans):
                continue
            n = count_ident_occurrences(code, name)
            if n <= 1:
                line = code[:m.start()].count("\n") + 1
                dead_static_var.append({
                    "file": str(f).replace("\\", "/"),
                    "line": line,
                    "name": name,
                    "occurrences": n,
                })

    # ---- C 类：跨文件导出符号引用计数（只登记，不判死）----
    corpus: dict[str, str] = {}
    all_files = sorted(iter_source_files(root))
    for f in all_files:
        try:
            corpus[str(f)] = strip_comments_and_strings(
                f.read_text(encoding="utf-8", errors="replace"))
        except Exception:
            pass

    # 从头文件的 extern "C" 块里抽导出函数
    for f in all_files:
        if not f.name.endswith(".h"):
            continue
        code = corpus.get(str(f), "")
        for m in re.finditer(r'extern\s+"C"\s*\{(.*?)\}', code, re.DOTALL):
            for fm in RE_EXPORT_FN.finditer(m.group(1)):
                name = fm.group(1)
                total = sum(count_ident_occurrences(c, name)
                            for c in corpus.values())
                if total <= 2:  # 头声明 + 实现，无第三方调用
                    line = code[:m.start()].count("\n") + 1
                    exported.append({
                        "file": str(f).replace("\\", "/"),
                        "line": line,
                        "name": name,
                        "total_refs": total,
                    })

    # ---- D 类：头文件声明但全库零引用（跨文件统计）----
    # 判据：全库出现次数 <= 2（声明 + 定义），即没有任何第三方调用点。
    # ⚠️ 仍可能是「对外 ABI 契约 / 未来预留」，故只取证不自动判死。
    # ⚠️ 正则踩坑（第 83 轮实测）：若把「类型与函数名之间的分隔符」写成可选 `[\s\*&~]?`，
    #    前面的类型部分 `[...]*?` 非贪婪会把函数名**首字符吃掉** —— 实测 `LOG` 被判成 `OG`、
    #    `DropExistingConnection` 判成 `ropExistingConnection`（全库 0 引用，假死代码）。
    #    修法：用 lookbehind `(?<![\w:~])` 强锁「函数名必须是完整标识符的开头」。
    RE_DECL_FN = re.compile(
        r'^[ \t]*(?:virtual\s+|static\s+|inline\s+|explicit\s+)*'
        r'[A-Za-z_][\w:<>,\*&\s]*?[\s\*&~](?<![\w:~])([A-Za-z_]\w*)\s*\([^;{)]*\)\s*'
        r'(?:const\s*)?(?:override\s*)?(?:noexcept\s*)?;',
        re.MULTILINE,
    )
    dead_decl: list[dict] = []
    seen_decl: set[str] = set()
    for f in all_files:
        if not f.name.endswith(".h"):
            continue
        code = corpus.get(str(f), "")
        class_spans = iter_class_body_spans(code)
        for m in RE_DECL_FN.finditer(code):
            name = m.group(1)
            if name in ("if", "for", "while", "switch", "return", "sizeof",
                        "case", "operator", "define", "include"):
                continue
            if is_false_positive_name(name):
                continue
            if not in_any_span(m.start(), class_spans):
                continue  # D 类只看类内声明（自由函数声明误判率过高）
            key = f"{f}:{name}"
            if key in seen_decl:
                continue
            seen_decl.add(key)
            total = sum(count_ident_occurrences(c, name) for c in corpus.values())
            if total <= 2:
                dead_decl.append({
                    "file": str(f).replace("\\", "/"),
                    "line": code[:m.start()].count("\n") + 1,
                    "name": name,
                    "total_refs": total,
                })

    print("=" * 62)
    print("  死代码取证审计（内部链接符号）")
    print("=" * 62)
    print(f"扫描文件数            : {len(files)}")
    print(f"A 类 static 函数(零引用): {len(dead_static_fn)}")
    print(f"B 类 static 变量(零引用): {len(dead_static_var)}")
    print(f"C 类 导出 API(低引用)  : {len(exported)}  [仅登记，不自动判死]")
    print(f"D 类 头文件声明零引用  : {len(dead_decl)}  [需人工确认，不自动判死]")
    print("-" * 62)

    if dead_static_fn:
        print("\n[A 类] 文件内 static 函数 —— 定义处外零出现：")
        for d in dead_static_fn[:60]:
            print(f"  {d['file']}:{d['line']} | {d['name']} | occ={d['occurrences']}")
        if len(dead_static_fn) > 60:
            print(f"  ... 还有 {len(dead_static_fn) - 60} 条")

    if dead_static_var:
        print("\n[B 类] 文件内 static 变量 —— 定义处外零出现：")
        for d in dead_static_var[:40]:
            print(f"  {d['file']}:{d['line']} | {d['name']} | occ={d['occurrences']}")
        if len(dead_static_var) > 40:
            print(f"  ... 还有 {len(dead_static_var) - 40} 条")

    if exported:
        print("\n[C 类] 导出 API 低引用（可能是对外 ABI 契约，删前须确认）：")
        for d in exported[:30]:
            print(f"  {d['file']}:{d['line']} | {d['name']} | refs={d['total_refs']}")
        if len(exported) > 30:
            print(f"  ... 还有 {len(exported) - 30} 条")

    if dead_decl:
        print("\n[D 类] 头文件内声明 —— 全库引用 <= 2（需人工确认是否为对外契约）：")
        for d in dead_decl[:40]:
            print(f"  {d['file']}:{d['line']} | {d['name']} | refs={d['total_refs']}")
        if len(dead_decl) > 40:
            print(f"  ... 还有 {len(dead_decl) - 40} 条")

    if args.json:
        payload = {
            "dead_static_fn": dead_static_fn,
            "dead_static_var": dead_static_var,
            "low_ref_exported": exported,
            "dead_decl": dead_decl,
        }
        with io.open(args.json, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, ensure_ascii=False, indent=2)
        print(f"\nJSON 已写出: {args.json}")

    print("-" * 62)
    n_dead = len(dead_static_fn) + len(dead_static_var)
    print(f"结论: A+B 类死代码 {n_dead} 处")
    print("=" * 62)
    return 1 if n_dead else 0


if __name__ == "__main__":
    sys.exit(main())
