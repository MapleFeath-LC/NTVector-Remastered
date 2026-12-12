#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
全模块「声明 ↔ 定义」一致性扫描器（第 84 轮新增）。

⚠ 命名：本器是**报告型**脚本，故意不叫 `_audit_*.py` —— `tools/run_all_checks.sh`
  以 `tools/_audit_*.py` **glob 自动发现**守门器，而本器在发现残留时会以退出码 1
  报告（例如 `init_ctypes`），若纳入 glob 会把全量门禁染红。与第 83 轮的
  `deadcode_scan.py` 同一处置。待残留清零后可提升为 `_audit_decl_def.py`。

## 它为什么存在

`_audit_neolib_api.py` 的 A 类只覆盖 `Core/NeoLib.{h,cpp}`。同一条判据
（**声明的必须有定义**）在其它模块同样成立：头文件里声明了一个自由函数，
全库却找不到函数体 —— 任何调用点都会得到 **LNK2019 未解析外部符号**（链接失败），
即「这个函数不可调用」。反过来，删函数时若只删定义、忘了删声明，也会在这里暴露。

## 判据

| 类 | 判据 | 期望 |
|----|------|------|
| A | `application/**/*.h`（自有头）文件作用域的自由函数声明，全库无函数体 | 0 |
| C | 扫描面地板：解析出的头声明数 ≥ 60（防正则被改坏后「零问题」假绿） | 必须成立 |

## 防假阳性（踩过的坑，逐条写在代码里）

1. **不能按花括号深度判断「是否是类成员」** —— `extern "C" {` 与 `namespace X {`
   会把整份 NeoLib.h 顶到 depth 1，按深度排除会**漏掉全部声明**（假阴性）。
   改法：给 `{` 分类（class / namespace / extern-C / 其它），只有 **class 栈非空**
   才跳过（成员函数不查）。
2. **返回类型正则不能吃掉函数名首字符**（账本第 83 轮：`LOG`→`OG`）——
   一律用「`(` 前紧邻的标识符」定位函数名，不做贪婪类型匹配。
3. **预处理器宏体是最大假阳性源**：`#define dct_bfly32o(...) { ... }` 的宏体自带
   花括号与「名字(」形式，会被当成函数定义/声明。**必须在解析前整行剔除 `#` 指令**
   （stb_image.h 实测制造 20+ 假 A）。
4. **源码目录里的单头第三方库**（`Core/stb_image*.h`、`Network/httplib.h`）与
   **兼容 shim**（`Py3Compat.h`/`socket_static.h`）不是本工程自有 API，按文件跳过。
5. **宏生成的函数**（NeoLib 的 `ABILITY_GETTER`/`ABILITY_SETTER`、CPython 的
   `PyMODINIT_FUNC` 生成 `PyInit_*`）在声明侧是普通原型、定义侧是宏 ⇒ 会假 A。
   NeoLib.h 由专用守门器 `_audit_neolib_api.py`（理解宏）覆盖，**本器跳过它**；
   `PyInit_*` 前缀一并排除。

## 自检

`--selftest` 造两组迷你工程：齐全(清) / 缺定义(A 命中)，全对才算可信。

## 与 `_audit_neolib_api.py` 的分工

NeoLib.h 跳过（宏密集，另有专用器）；本器负责**其余全部自有头**。两者互补，不重复。

6. **函数体里的调用会被当成声明**：`append(x);` 这种语句同样满足「标识符 + `(`」。
   教训：只在**纯透明作用域**（花括号栈里只有 `namespace`/`extern "C"`）收声明 ——
   栈里出现 `class`（成员）或 `other`（函数体/初始化列表）即跳过。实测假阳性 20→1。

用法：
  python tools/decl_def_scan.py              # 正式检查
  python tools/decl_def_scan.py --selftest   # 阳性对照
退出码：0 = A/C 通过；1 = 有 A 或地板不成立。
"""
from __future__ import annotations

import os
import re
import sys
import shutil
import tempfile

ROOT = r"E:/source_code/Vector_312/Vector"
APP = os.path.join(ROOT, "application")
REPORT = os.path.join(ROOT, "tools", "_decl_def_report.txt")

EXCLUDE_DIRS = {"include", "build", "build_tools", "x64", "third_party",
                "__pycache__", ".git", ".workbuddy", "obj"}

# 单头第三方库 / 兼容 shim（不是本工程自有 API）
SKIP_BASENAMES = {
    "NeoLib.h",              # 宏密集，由 _audit_neolib_api.py 专门覆盖
    "stb_image.h", "stb_image_write.h", "stb_image_resize.h", "stb_image_resize2.h",
    "stb_truetype.h", "stb_vorbis.c", "stb_ds.h",
    "httplib.h", "socket_static.h", "Py3Compat.h",
    "json.h", "json.hpp", "msgpack.hpp", "sol.hpp",
}
SKIP_NAME_PREFIXES = ("PyInit_", "Py_", "_Py", "PyUnicode_", "PyObject_", "PyArg_")

KEYWORDS = {
    "if", "for", "while", "switch", "return", "sizeof", "catch", "throw", "decltype",
    "static_assert", "alignof", "alignas", "noexcept", "operator", "and", "or", "not",
    "case", "do", "else", "new", "delete", "this", "const_cast", "static_cast",
    "reinterpret_cast", "dynamic_cast", "typeid", "co_await", "co_return", "co_yield",
}

FLOOR_DECLARED = 60


def _skip_name(nm: str) -> bool:
    return nm in KEYWORDS or nm.isupper() or nm.startswith(SKIP_NAME_PREFIXES)


def strip_code(s: str) -> str:
    """去注释、字符串内容，并**整行剔除预处理指令**（保留换行）。"""
    out = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if s.startswith("/*", i):
            j = s.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * s.count("\n", i, j))
            i = j
        elif s.startswith("//", i):
            j = s.find("\n", i)
            j = n if j < 0 else j
            out.append("\n" * s.count("\n", i, j))
            i = j
        elif c == '"' or c == "'":
            q = c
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
            out.append('""')
            i = j
        else:
            out.append(c)
            i += 1
    text = "".join(out)
    # 整行剔除 `#` 预处理指令（宏体里的花括号/`名字(` 是头号假阳性源）
    return re.sub(r"(?m)^[ \t]*#[^\n]*", "", text)


def iter_files(exts):
    for dp, dns, fns in os.walk(APP):
        dns[:] = [d for d in dns if d not in EXCLUDE_DIRS]
        for fn in fns:
            if os.path.splitext(fn)[1].lower() in exts and fn not in SKIP_BASENAMES:
                yield os.path.join(dp, fn)


# ---------------------------------------------------------------------------
# 定义侧：收集全库「名字后跟 (…){」的函数名
# ---------------------------------------------------------------------------
RE_DEF = re.compile(r'([A-Za-z_]\w*)\s*\([^;{}]*\)\s*(?:const\s*)?(?:noexcept[^;{}]*)?\{')


def collect_definitions():
    names = set()
    for p in iter_files({".cpp", ".c", ".h", ".hpp"}):
        try:
            src = strip_code(open(p, "rb").read().decode("utf-8", "replace"))
        except OSError:
            continue
        for m in RE_DEF.finditer(src):
            nm = m.group(1)
            if _skip_name(nm):
                continue
            names.add(nm)
    return names


# ---------------------------------------------------------------------------
# 声明侧：头文件「文件作用域」（class 栈为空）的自由函数声明
# ---------------------------------------------------------------------------
def classify_brace(stmt: str) -> str:
    t = stmt.strip()
    if re.search(r'\b(class|struct|union)\b', t):
        return "class"
    if re.search(r'\bnamespace\b', t):
        return "ns"
    if re.search(r'\bextern\s+"C"', t):
        return "ext"
    return "other"


def extract_decl_name(stmt: str):
    t = stmt.strip()
    if not t:
        return set()
    low = t.lower()
    if t.startswith("#"):
        return set()
    for bad in ("typedef", "using ", "friend ", "template", "inline ", "static ",
                "constexpr ", "= default", "= delete", "= 0", "return ", "extern \"C\"",
                "throw ", "decltype", "operator"):
        if low.startswith(bad) or bad in low:
            return set()
    p = t.find("(")
    if p < 0:
        return set()
    if "=" in t[:p]:
        return set()
    m = re.search(r'([A-Za-z_]\w*)\s*$', t[:p])
    if not m:
        return set()
    nm = m.group(1)
    if _skip_name(nm):
        return set()
    return {nm}


def scan_header(path):
    src = strip_code(open(path, "rb").read().decode("utf-8", "replace"))
    found = set()
    stack = []
    stmt_start = 0
    for i, c in enumerate(src):
        if c in "{;}" :
            stmt = src[stmt_start:i]
            if c == "{":
                stack.append(classify_brace(stmt))
            elif c == "}":
                if stack:
                    stack.pop()
            else:
                # 只在「纯透明作用域」里收声明：栈里出现 class（成员）或 other
                # （函数体 / 初始化列表）都说明当前不在 `extern "C"`/`namespace` 顶层。
                # ⚠ 早期版本只挡 class ⇒ 函数体里的 `append(x);` 之类调用被当成声明。
                if not any(k in ("class", "other") for k in stack) and "(" in stmt:
                    found |= extract_decl_name(stmt)
            stmt_start = i + 1
    return found


def scan_all_declarations():
    decl = {}
    for p in iter_files({".h", ".hpp"}):
        for nm in scan_header(p):
            decl.setdefault(nm, p)
    return decl


def analyze(decl, defs):
    return [(nm, path) for nm, path in sorted(decl.items()) if nm not in defs]


def run(verbose=True):
    defs = collect_definitions()
    decl = scan_all_declarations()
    a_class = analyze(decl, defs)

    lines = []
    lines.append("全模块「声明 ↔ 定义」一致性守门器报告")
    lines.append("=" * 64)
    lines.append(f"扫描：自有头 {len(decl)} 个声明名 / 全库 {len(defs)} 个定义名")
    lines.append("")
    lines.append(f"[A] 头声明、全库无定义 : {len(a_class)}")
    for nm, p in a_class:
        lines.append(f"      - {nm}  <- {os.path.relpath(p, ROOT)}")
    floor_ok = len(decl) >= FLOOR_DECLARED
    lines.append(f"[C] 扫描面地板（>= {FLOOR_DECLARED}）: {'OK' if floor_ok else 'FAIL'}")
    lines.append("")
    ok = (len(a_class) == 0) and floor_ok
    lines.append(f"结论：{'PASS' if ok else 'FAIL'}（A = {len(a_class)}）")
    text = "\n".join(lines)
    with open(REPORT, "w", encoding="utf-8") as f:
        f.write(text + "\n")
    if verbose:
        print(text)
    return 0 if ok else 1


# ---------------------------------------------------------------------------
def selftest():
    tmp = tempfile.mkdtemp(prefix="decl_def_")
    app = os.path.join(tmp, "application")
    os.makedirs(app)
    cases = {
        "ok.h": "int ok_fn(int a);\n",
        "ok.cpp": "int ok_fn(int a) { return a; }\n",
        "miss.h": "int missing_fn(int a);\n",
        "miss.cpp": "int other_fn(int a) { return a; }\n",
        # 宏体不得产生假 A
        "macro.h": "#define M(a) { a }\nint real_fn(int a);\n",
        "macro.cpp": "int real_fn(int a) { return a; }\n",
        # 类成员不查
        "cls.h": "struct S { void member_fn(int a); };\n",
    }
    for fn, body in cases.items():
        open(os.path.join(app, fn), "w", encoding="utf-8").write(body)
    global APP
    old = APP
    APP = app
    try:
        defs = collect_definitions()
        decl = scan_all_declarations()
        a_names = {nm for nm, _ in analyze(decl, defs)}
        ok = (a_names == {"missing_fn"})
        print(f"[selftest] A={sorted(a_names)} (expect ['missing_fn']) => {'PASS' if ok else 'FAIL'}")
        return 0 if ok else 1
    finally:
        APP = old
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(run())
