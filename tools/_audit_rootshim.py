#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
根 shim 完整性守门器（第 68 轮新增）。

## 背景（它为什么存在）

`application/` 采用「**根 shim + 真实文件在子目录**」的双层布局，例如：

    application/SubChunkClient.h          <- 根 shim：仅一行 #include "Packets/SubChunkClient.h"
    application/Packets/SubChunkClient.h  <- 真实内容

MSVC 的包含路径（见 tools/syntax_check.sh 的 INCLUDE）**只有 `application/` 与
`application/include/**`，没有 `application/Packets/`**。于是：

  * 同目录 include（`application/Packets/A.cpp` 写 `#include "A.h"`）—— 能解析（includer 目录）；
  * 跨目录 include（`application/Core/B.cpp` 写 `#include "SetActorData.h"`）—— **只有根 shim 存在时才能解析**。

漏建根 shim ⇒ MSVC 报 `fatal error C1083: 无法打开包括文件`，**整个 TU 编不过**。
第 67 轮新增的 `EntityMetadata.h` / `SetActorData.h` 正是这样漏掉的（本轮修）。

## 判据

对 `application/**` 下每个源文件里的每个 `#include "xxx.h"`（引号形式 = 本地头）：

    解析成功 ⇔ 以下任一成立
      ①  includer 所在目录/xxx.h 存在
      ②  application/xxx.h 存在（根 shim）
      ③  application/include/** 下能找到（第三方头，INCLUDE 里已逐条登记）

    都不成立时，再区分两类：
      * 全库（含 application/include/**）都找不到该头 ⇒ **系统头 / Python 头 / 标准库**，
        不属本检查器范围（例：`Python.h`、`random`）→ 不报。
      * 全库**找得到**，但只在 `application/` 的**子目录**里（不在 include/、不在根）
        ⇒ **漏了根 shim** → 报 FAIL。这正是本检查器要抓的东西。

## 自检 + 阳性对照

`--selftest` 会造一个临时工程：同目录 include（应 OK）、跨目录缺 shim（应报）、
跨目录有 shim（应 OK）。三者必须分别落在预期类别，否则本检查器不可信。
"""
import os
import re
import sys
import tempfile
import shutil

ROOT = r"E:/source_code/Vector_312/Vector"
APP = os.path.join(ROOT, "application")

# 只扫「我们自己写的」源文件：排除第三方头目录与构建产物。
SKIP_DIR_PARTS = {
    "include", "out", "x64", "Program", ".vs", "__pycache__",
    "build", "obj", "Release", "Debug",
}
EXTS = (".cpp", ".h", ".hpp", ".cc", ".cxx")

# #include "xxx.h"（只认引号形式；尖括号形式是系统/第三方头，不属本检查范围）
INC_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)

# INCLUDE 路径中「application 之外的第三方根」，用于判定第三方头。
# 注：application/include 下的头无论多深都能解析到 —— 因为 INCLUDE 里逐条列了子目录；
# 为保守起见，这里把 application/include 下的任意深度都当作「可解析」。
THIRD_PARTY_PREFIX = os.path.join(APP, "include")


def iter_sources(root):
    for dirpath, dirnames, filenames in os.walk(root):
        parts = set(os.path.normpath(dirpath).split(os.sep))
        if parts & SKIP_DIR_PARTS:
            dirnames[:] = []
            continue
        # 再按相对路径过滤（parts 里含盘符等噪音，故用相对段判断）
        rel = os.path.relpath(dirpath, root)
        if rel != "." and (set(rel.split(os.sep)) & SKIP_DIR_PARTS):
            dirnames[:] = []
            continue
        for fn in filenames:
            if fn.endswith(EXTS):
                yield os.path.join(dirpath, fn)


def find_real_header(name):
    """在 application/（**含 include/**）下递归找同名头。

    刻意**不跳过** include/：只有找到第三方头，才能把「第三方头」与「漏根 shim」
    区分开 —— 这正是本检查器的核心判据。
    """
    base = os.path.basename(name)
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames
                       if d not in {"out", "x64", "Program", ".vs", "__pycache__", "build", "obj"}]
        if base in filenames:
            return os.path.join(dirpath, base)
    return None


def check_file(path):
    """返回该文件里「漏根 shim」的头清单 [(inc, 真实路径)]。"""
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return []
    problems = []
    incdir = os.path.dirname(path)
    for inc in INC_RE.findall(text):
        # ① includer 同目录
        if os.path.isfile(os.path.join(incdir, inc)):
            continue
        # ② 根 shim（application/ 直下）
        if os.path.isfile(os.path.join(APP, inc)):
            continue
        # ③ 第三方（application/include 下任意深度 —— INCLUDE 里已逐条登记，必能解析）
        if os.path.isfile(os.path.join(THIRD_PARTY_PREFIX, inc)):
            continue
        # 兜底：全库（含第三方目录）找同名头，用于区分「第三方」/「漏 shim」/「外部头」
        real = find_real_header(inc)
        if real is None:
            continue                       # 系统头 / Python.h / 标准库 —— 不属本检查范围
        if os.path.normpath(real).startswith(os.path.normpath(THIRD_PARTY_PREFIX)):
            continue                       # 第三方头（路径深度不定，已在 include/ 下）
        problems.append((inc, real))       # 只在 application/ 子目录里 ⇒ 漏了根 shim
    return problems


def run_scan():
    total_files = 0
    problems = []
    for src in sorted(iter_sources(APP)):
        total_files += 1
        for inc, real in check_file(src):
            problems.append((os.path.relpath(src, ROOT), inc, real))
    return total_files, problems


def selftest():
    tmp = tempfile.mkdtemp(prefix="rootshim_selftest_")
    try:
        # 布局：tmp/app/Sim.h（根 shim）、tmp/app/Sub/Real.h（真实）、tmp/app/Sub/Same.cpp（同目录）
        app = os.path.join(tmp, "app")
        sub = os.path.join(app, "Sub")
        os.makedirs(sub, exist_ok=True)
        with open(os.path.join(sub, "Real.h"), "w", encoding="utf-8") as f:
            f.write("#pragma once\n")
        with open(os.path.join(app, "Shim.h"), "w", encoding="utf-8") as f:
            f.write('#pragma once\n#include "Sub/Real.h"\n')
        # A：同目录 include -> 应 OK
        with open(os.path.join(sub, "Same.cpp"), "w", encoding="utf-8") as f:
            f.write('#include "Real.h"\nint a(){return 0;}\n')
        # B：跨目录且**有** shim -> 应 OK
        with open(os.path.join(sub, "CrossOk.cpp"), "w", encoding="utf-8") as f:
            f.write('#include "Shim.h"\nint b(){return 0;}\n')
        # C：跨目录且**缺** shim -> 应报。
        #    注意放在 app/ 直下（不是 Sub/）：真实头 Real.h 只在 Sub/ 里，
        #    从 app/ include "Real.h" 解析不到 ⇒ 正是「漏根 shim」的形态。
        #    （若写成 include 一个全库都不存在的名字，新口径会判为「外部头」而不报 —— 那是另一类。）
        with open(os.path.join(app, "CrossBad.cpp"), "w", encoding="utf-8") as f:
            f.write('#include "Real.h"\nint c(){return 0;}\n')

        # 在被测函数上复用：临时把 APP 指过去
        global APP
        real_app = APP
        APP = app
        try:
            got = {}
            for name, where in (("Same.cpp", sub), ("CrossOk.cpp", sub), ("CrossBad.cpp", app)):
                got[name] = check_file(os.path.join(where, name))
        finally:
            APP = real_app

        checks = [
            ("同目录 include 不报",        len(got["Same.cpp"]) == 0),
            ("跨目录有 shim 不报",         len(got["CrossOk.cpp"]) == 0),
            ("跨目录缺 shim 必须报 1 条",  len(got["CrossBad.cpp"]) == 1),
            ("缺 shim 报的是 Real.h",      got["CrossBad.cpp"] and got["CrossBad.cpp"][0][0] == "Real.h"),
        ]
        ok = True
        for name, passed in checks:
            print(f"  selftest {'PASS' if passed else 'FAIL'}: {name}")
            ok = ok and passed
        return ok
    finally:
        for dirpath, dirnames, filenames in os.walk(tmp, topdown=False):
            for fn in filenames:
                os.remove(os.path.join(dirpath, fn))
            os.rmdir(dirpath)


def main():
    if "--selftest" in sys.argv:
        ok = selftest()
        print("SELFTEST", "OK" if ok else "FAILED")
        return 0 if ok else 1

    total, problems = run_scan()
    print(f"scanned files: {total}")
    print(f"missing root shims: {len(problems)}")
    for src, inc, real in problems:
        print(f"  FAIL {src}: #include \"{inc}\" "
              f"（真实文件在 {os.path.relpath(real, ROOT)}，需补根 shim application/{inc}）")
    print("FAIL" if problems else "PASS")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
