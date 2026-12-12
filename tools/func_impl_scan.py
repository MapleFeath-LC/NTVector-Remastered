#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""函数体「实现真实性」审计器（第 84 轮新增）。

⚠ 命名：报告型脚本，**故意不叫** `_audit_*.py` —— `tools/run_all_checks.sh`
  以 `tools/_audit_*.py` glob 自动发现守门器；本器会把「疑似占位」全部列出，
  若纳入 glob 会把全量门禁染红。与 `deadcode_scan.py` / `decl_def_scan.py`
  同一处置。

## 它回答的问题

「这个函数被调用时，能不能拿到**真实返回内容 / 真实副作用**？」
—— 与 `decl_def_scan.py`（声明↔定义，管「能不能链接」）互补：
本器管「链上了之后，函数体里到底有没有真东西」。

## 判据（命中 = 可疑，需人工复核；**不是**一律判死）

| 类 | 判据 | 语义 |
|----|------|------|
| EMPTY       | 函数体去掉 `(void)x;` 后为空 | 无论怎么调用都没有副作用/返回值 |
| RET_LITERAL | 函数体仅 `return <纯字面量>;`（无参构造 / 空容器 / nullptr / 0 / false） | 返回值与入参、成员无关 ⇒ 恒值 |
| LOG_RETURN  | 函数体仅「日志语句 + `return <字面量>;`」 | 典型 stub：提示一句就返回假值 |
| THROW_STUB  | 函数体仅 `throw ...;` | 明确「未实现」抛异常 |
| TODO_MARK   | 函数体（含注释）含 TODO/FIXME/占位/未实现/stub | 作者自承未完成 |

## 为什么「命中 ≠ 缺陷」

接口空 override（callback 基类）、setter/getter、平台条件 stub、虚函数可选实现
都可能是**合法的**。本器只负责把可疑面**收敛到可人工复核的规模**，并给出
函数名 / 文件 / 行号 / 体摘要，供逐条判定。

## 踩过的坑（写在代码里）

1. **花括号平衡必须用掩码文本**：字符串 / 字符 / 注释里的 `{}` 会让深度计数错乱。
   但 TODO 标记**恰恰在注释里** ⇒ 掩码必须**保持长度与换行**，才能用同一索引回读原文。
2. **`__declspec(dllexport)` / `__cdecl` 会被当成函数名**（标识符紧跟 `(`）⇒ 入关键字表。
3. **析构 `~Foo() {}` 会把 `Foo` 当函数名** ⇒ 检查匹配点前一个非空白字符是否为 `~`。
4. **宏体**：整行剔除 `#` 指令（`#define M(a) {a}` 自带括号）。
5. **lambda**：`[](int x){}` 的 `(` 前是 `]` 不是标识符 ⇒ 天然不命中。

用法：
  python tools/func_impl_scan.py                 # 全量
  python tools/func_impl_scan.py --path NeoLib   # 只看路径含 NeoLib 的
  python tools/func_impl_scan.py --selftest      # 阳性对照
退出码：恒 0（报告型）。
"""
from __future__ import annotations

import os
import re
import sys
import shutil
import tempfile

ROOT = r"E:/source_code/Vector_312/Vector"
APP = os.path.join(ROOT, "application")
REPORT = os.path.join(ROOT, "tools", "_func_impl_report.txt")

EXCLUDE_DIRS = {"include", "build", "build_tools", "x64", "third_party",
                "__pycache__", ".git", ".workbuddy", "obj"}

# 单头第三方库 / 兼容 shim（不是本工程自有 API）
SKIP_BASENAMES = {
    "stb_image.h", "stb_image_write.h", "stb_image_resize.h", "stb_image_resize2.h",
    "stb_truetype.h", "stb_vorbis.c", "stb_ds.h",
    "httplib.h", "socket_static.h", "Py3Compat.h",
    "json.h", "json.hpp", "msgpack.hpp", "sol.hpp",
}

# 属性 / 调用约定宏（会被误当函数名，因为标识符紧跟 `(`）
KEYWORDS = {
    "if", "for", "while", "switch", "return", "sizeof", "catch", "throw", "decltype",
    "static_assert", "alignof", "alignas", "noexcept", "operator", "and", "or", "not",
    "case", "do", "else", "new", "delete", "this",
    "__declspec", "__cdecl", "__stdcall", "__fastcall", "__thiscall", "__vectorcall",
    "__forceinline", "__inline", "__restrict", "extern", "typedef",
    "__attribute__", "__attribute", "__asm__", "asm", "__extension__", "__declspec_guard",
}


# ---------------------------------------------------------------------------
# 掩码：去注释 / 字符串内容，**保持长度与换行**（便于回读原文的 TODO）
# ---------------------------------------------------------------------------
def mask_code(s: str) -> str:
    a = list(s)
    i, n = 0, len(s)
    while i < n:
        if s.startswith("/*", i):
            j = s.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if a[k] != "\n":
                    a[k] = " "
            i = j
        elif s.startswith("//", i):
            j = s.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                a[k] = " "
            i = j
        elif s[i] == '"' or s[i] == "'":
            q = s[i]
            j = i + 1
            while j < n:
                if s[j] == "\\":
                    j += 2
                    continue
                if s[j] == q:
                    j += 1
                    break
                if s[j] == "\n":
                    break
                j += 1
            for k in range(i + 1, min(j - 1, n) if j > i + 1 else i + 1):
                if a[k] != "\n":
                    a[k] = " "
            i = j
        else:
            i += 1
    text = "".join(a)
    # 整行剔除 `#` 指令（保持长度：用空格覆盖）
    text = re.sub(r"(?m)^[ \t]*#[^\n]*", lambda m: " " * len(m.group(0)), text)
    return text


def iter_files(exts, path_filter=None):
    for dp, dns, fns in os.walk(APP):
        dns[:] = [d for d in dns if d not in EXCLUDE_DIRS]
        for fn in fns:
            if os.path.splitext(fn)[1].lower() not in exts:
                continue
            if fn in SKIP_BASENAMES:
                continue
            full = os.path.join(dp, fn)
            if path_filter and path_filter.lower() not in full.replace("\\", "/").lower():
                continue
            yield full


# 名字 后跟 平衡的 (…) 再可选 const/noexcept/->ret，再 `{`
RE_DEF = re.compile(
    r'([A-Za-z_]\w*)\s*\([^{};]*\)\s*(?:const\s*)?(?:noexcept\b[^{};]*)?(?:->[^{};]+)?\{'
)


def body_span(masked: str, brace_idx: int):
    depth = 0
    i = brace_idx
    n = len(masked)
    while i < n:
        c = masked[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return brace_idx + 1, i
        i += 1
    return brace_idx + 1, n


RE_VOID_CAST = re.compile(r'\(void\)\s*\w+\s*;')
LIT = (r'(?:nullptr|NULL|true|false|-?\d+(?:\.\d+)?f?|""|\'\'|\{\})')
RE_RET_LIT = re.compile(r'^return\s*(?:' + LIT + r');$')
# ⚠ 只认「显式空容器构造」`std::vector<T>()` / `Type<T>()`。
#   普通 `return foo();`（无参转发调用）**不是**假返回 —— 早期版本把它算进来，
#   导致 `GetClientPlayerPos()`→`GetPlayerPos()` 这类转发被误判（假阳性）。
RE_RET_EMPTY_CTOR = re.compile(
    r'^return\s*(?:std::[A-Za-z_]\w*(?:<[^;()]*>)?|[A-Za-z_]\w*<[^;()]*>)\s*\(\s*\)\s*;$')
RE_LOG = re.compile(r'^(?:LOG\w*|WARN\w*|ERROR\w*|INFO\w*|DEBUG\w*|printf|fprintf|puts|'
                    r'std::(?:cerr|cout)|PyErr_\w+|PySys_\w+)\b')
RE_THROW = re.compile(r'^throw\b')
# ⚠ 「占位 / stub / placeholder / XXX」**不能进关键词**：
#   - 中文注释里「名字永久占位」是描述结构名占用表，与「代码占位」无关；
#   - `\bXXX\b` 在 re.I 下会命中注释里的 `geometry.xxx`（实测把一份完整实现判成 TODO）。
#   只保留真正的待办/未实现标记。
RE_TODO = re.compile(r'\bTODO\b|\bFIXME\b|未实现|尚未实现|NotImplemented|'
                     r'unimplemented|not\s+implemented', re.I)
# 名称即声明「空操作」的（合法）
RE_NOOP_NAME = re.compile(r'(?:^|_)(?:noop|nop|no_op)$|noop|_del_noop', re.I)


def classify(body_raw: str, body_code: str, name: str = ""):
    """返回 (类别, 摘要)；None 表示不命中。"""
    inner_raw = RE_VOID_CAST.sub("", body_code).strip()
    inner = re.sub(r"\s+", "", inner_raw)
    if inner == "":
        # 细分：构造/回调空体通常合法，降为低优先；其余空体高优先
        if RE_NOOP_NAME.search(name):
            cat = "NOOP"
        elif name[:1].isupper():
            cat = "EMPTY_CTOR?"          # 构造/析构/类名风格的成员
        elif re.match(r'on[A-Z]', name) or re.match(r'On[A-Z]', name):
            cat = "EMPTY_CALLBACK?"      # onXxx 回调空实现
        else:
            cat = "EMPTY"
    elif RE_RET_LIT.match(inner) or RE_RET_EMPTY_CTOR.match(inner):
        cat = "RET_LITERAL"
    elif RE_THROW.match(inner_raw):   # ⚠ 必须用带空白的 inner_raw：去空白后 `throw\b` 会失效
        cat = "THROW_STUB"
    else:
        stmts = [s for s in inner.split(";") if s]
        if stmts:
            last = stmts[-1]
            head = stmts[:-1]
            if (last.startswith("return") and
                    RE_RET_LIT.match(last + ";") and
                    head and all(RE_LOG.match(h) for h in head)):
                cat = "LOG_RETURN"
            else:
                cat = None
        else:
            cat = None
    if cat is None and RE_TODO.search(body_raw):
        cat = "TODO_MARK"
    elif cat is not None and RE_TODO.search(body_raw):
        cat += "+TODO"
    if cat is None:
        return None
    return cat, re.sub(r"\s+", " ", body_code.strip())[:70]


def scan_file(path):
    """返回 [(行号, 函数名, 类别, 摘要), ...]"""
    try:
        raw = open(path, "rb").read().decode("utf-8", "replace")
    except OSError:
        return []
    masked = mask_code(raw)
    out = []
    for m in RE_DEF.finditer(masked):
        name = m.group(1)
        if name in KEYWORDS or name.isupper():
            continue
        # 析构：匹配点前一个非空白字符是 `~`
        k = m.start() - 1
        while k >= 0 and masked[k] in " \t\r\n":
            k -= 1
        if k >= 0 and masked[k] == "~":
            continue
        brace = m.end() - 1
        s, e = body_span(masked, brace)
        body_code = masked[s:e]
        body_raw = raw[s:e]
        r = classify(body_raw, body_code, name)
        if r is None:
            continue
        cat, summary = r
        line = raw.count("\n", 0, m.start()) + 1
        out.append((line, name, cat, summary))
    return out


def run(path_filter=None, verbose=True):
    hits = []
    nfiles = 0
    for p in iter_files({".cpp", ".c", ".h", ".hpp"}, path_filter):
        nfiles += 1
        for rec in scan_file(p):
            hits.append((os.path.relpath(p, ROOT),) + rec)

    by_cat = {}
    for h in hits:
        key = h[3].split("+")[0]      # ⚠ h = (rel, line, name, cat, summary)；cat 在下标 3
        by_cat[key] = by_cat.get(key, 0) + 1

    lines = []
    lines.append("函数体「实现真实性」审计报告（疑似占位 / 假返回）")
    lines.append("=" * 72)
    lines.append(f"扫描文件 {nfiles} 个；命中 {len(hits)} 处")
    lines.append("按类别：" + "  ".join(f"{k}={v}" for k, v in sorted(by_cat.items())))
    lines.append("")
    cur = None
    for h in sorted(hits):
        rel, line, name, cat, summary = h
        if rel != cur:
            lines.append(f"--- {rel} ---")
            cur = rel
        lines.append(f"  L{line:<5} [{cat:<14}] {name}   {summary}")
    text = "\n".join(lines)
    with open(REPORT, "w", encoding="utf-8") as f:
        f.write(text + "\n")
    if verbose:
        print(text)
    return hits


# ---------------------------------------------------------------------------
def selftest():
    tmp = tempfile.mkdtemp(prefix="func_impl_")
    app = os.path.join(tmp, "application")
    os.makedirs(app)
    src = r'''
// empty body -> EMPTY
void cbA(int a) { (void)a; }
// literal return -> RET_LITERAL
int getA() { return 0; }
// log + literal -> LOG_RETURN
int getB() { LOG("x"); return -1; }
// throw -> THROW_STUB
int getC() { throw std::logic_error("nope"); }
// TODO in comment -> TODO_MARK
int getD() { /* TODO: fill */ compute(); return g; }
// `geometry.xxx` style comment must NOT trip TODO (regression guard)
int getG() { /* 旧格式 geometry.xxx 兜底 */ return compute(); }
// real impl -> clean
int getE(int x) { return x * 2 + 1; }
// string with braces must not break balance
int getF() { const char* s = "}{"; return f(s); }
// destructor must be skipped
struct S { ~S() {} };
// lambda not a def
void g() { auto f = [](int x) { return x; }; f(1); }
'''
    open(os.path.join(app, "t.cpp"), "w", encoding="utf-8").write(src)
    global APP
    old = APP
    APP = app
    try:
        hits = []
        for p in iter_files({".cpp", ".c"}):
            for rec in scan_file(p):
                hits.append((rec[1], rec[2]))
        got = dict(hits)
        expect = {
            "cbA": "EMPTY", "getA": "RET_LITERAL", "getB": "LOG_RETURN",
            "getC": "THROW_STUB", "getD": "TODO_MARK",
        }
        bad = []
        for k, v in expect.items():
            if not got.get(k, "").startswith(v):
                bad.append(f"{k}: got {got.get(k)!r} expect {v}")
        for k in ("getE", "getF", "getG", "S", "f", "g"):
            if k in got:
                bad.append(f"{k}: false positive {got[k]!r}")
        print(f"[selftest] hits={hits}")
        print(f"[selftest] {'PASS' if not bad else 'FAIL'}")
        for b in bad:
            print("   !", b)
        return 0 if not bad else 1
    finally:
        APP = old
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    pf = None
    if "--path" in sys.argv:
        pf = sys.argv[sys.argv.index("--path") + 1]
    run(pf)
    sys.exit(0)
