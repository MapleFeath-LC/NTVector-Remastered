# -*- coding: utf-8 -*-
"""文档相对链接审计：把「docs/ 里相对链接整体失效」这类静默缺陷钉住。

背景
----
本工程历史上出过一次长期无人发现的坑：`docs/README.md` 曾是根 README 的中文副本，
里面的 `[x](docs/foo.md)` 从 `docs/` 内部解析会变成 `docs/docs/foo.md` —— 4 条链接
整体失效、且 3 个目标文件根本不存在。文件名对比发现不了这种问题，只有「按相对
路径解析后 stat 一次」才能发现。

判据
----
  A. LOCAL_LINKS_RESOLVE —— markdown 里的**本地相对链接**必须能解析到真实存在的文件。
  B. FLOOR —— 至少扫到 N 条本地链接（0 问题须先证明检查器真看了东西）。

⚠ 假阳性防线（本判据的成败点）
  1. 只扫**正文**：先剥掉 ``` 围栏代码块，再剥掉 `行内代码` —— 否则
     「把相对链接写成 `[项目架构](docs/项目架构与Py3迁移.md)`」这种**举例说明陷阱本身**
     的文字会被当成真链接报死链（第 72 轮实测：5 条命中全是这类误报）。
     ⚠ 剥行内代码必须按 **CommonMark 口径**：以 **N 个反引号开启、必须由恰好 N 个
     反引号闭合**（不能用 `` `[^`]*` `` 这种朴素配对）。第 72 轮第二次实测：
     `MEMORY.md` 里「用 ``` `` `[x](docs/foo.md)` `` ``` 举例说明」这种**多反引号嵌套**
     的写法，朴素正则会把中间那对反引号先配对掉，导致 `[x](docs/foo.md)` 落在
     「代码之外」被误报 —— 即**本判据自身的注释都踩了它想防的坑**。
  2. http/https/mailto/#锚点 一律跳过（不是本地路径）。
  3. 带 `#锚点` 的链接只校验锚点之前的路径部分。

用法：
    python tools/_audit_doclinks.py              # 扫真实文档
    python tools/_audit_doclinks.py --selftest   # 阳性对照（注入死链必须转 FAIL）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# 不参与扫描的目录（第三方 / 构建产物）
EXCLUDE_DIRS = ("third_party", ".git", "out", "build", "x64", "Program", ".vs", "node_modules")

MD_LINK = re.compile(r"\[([^\]]*)\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
FENCE = re.compile(r"^\s*(?:```|~~~)")

FLOOR = 30          # 至少扫到这么多条本地链接

# 不参与「相对路径解析」的 URL 前缀。
# ⚠ file: 必须在这里：它是**绝对路径**（形如 file:///e:/...）。把它当相对链接拼到
#   文档所在目录上，得到的是 `docs\file:\e:\...` 这种必然不存在的路径 ——
#   实测 327 条 file:// 链接**全部**被误报（其中 298 条指向本仓库、目标真实存在）。
#   绝对路径也不是仓库不变量（换台机器、换个盘符就失效），做存在性判定没有意义，
#   故只统计条数、不判定（见 check() 的 informational 行）。
SKIP_SCHEMES = ("http://", "https://", "mailto:", "#", "data:", "ftp://", "file:")

_OVERRIDE = {}


def strip_code_spans(line):
    """按 CommonMark 口径剥掉行内代码：`N 个反引号` 开启、`恰好 N 个` 闭合。

    朴素写法 `` `[^`]*` `` 在**多反引号嵌套**时会提前配对（见本文件头部防线 1），
    故此处按「反引号串长度必须相等」推进游标。
    """
    out = []
    i, n = 0, len(line)
    while i < n:
        if line[i] != "`":
            out.append(line[i])
            i += 1
            continue
        # 计数开启串长度
        j = i
        while j < n and line[j] == "`":
            j += 1
        run = j - i
        # 向右找**长度恰好相等**的闭合串
        k = j
        close_end = -1
        while k < n:
            if line[k] != "`":
                k += 1
                continue
            m = k
            while m < n and line[m] == "`":
                m += 1
            if m - k == run:
                close_end = m
                break
            k = m
        if close_end < 0:
            out.append(line[i:j])      # 未闭合 ⇒ 原样保留（按字面文本处理）
            i = j
        else:
            out.append(" " * (close_end - i))
            i = close_end
    return "".join(out)


def iter_markdown():
    for dirpath, dirnames, filenames in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if fn.endswith(".md"):
                yield os.path.join(dirpath, fn)


def read(p):
    rel = os.path.relpath(p, ROOT).replace(os.sep, "/")
    if rel in _OVERRIDE:
        return _OVERRIDE[rel]
    with io.open(p, encoding="utf-8-sig", errors="replace") as f:
        return f.read()


def strip_code(src):
    """剥掉围栏代码块与行内代码，保留行结构（行号可对齐）。"""
    out = []
    in_fence = False
    for line in src.split("\n"):
        if FENCE.match(line):
            in_fence = not in_fence
            out.append("")
            continue
        if in_fence:
            out.append("")
            continue
        out.append(strip_code_spans(line))
    return out


def scan_file(path):
    """扫单个 md 文件：返回 (本地链接数, 失效链接列表[(行号, url)])。

    ⚠ 抽成独立函数是为了让**自检可隔离**：早期自检直接跑 check()（全语料），
    于是语料里任何一条既有误报都会污染**每一个**用例、使 got 恒为 True
    （第 72 轮实测：MEMORY.md 的一条误报让 7 个用例全部失真 —— 自检看着在跑，
    其实什么都没验）。自检必须只扫「被注入的那一个文件」。
    """
    bad = []
    n_links = 0
    n_fileurl = 0
    base = os.path.dirname(path)
    for i, line in enumerate(strip_code(read(path)), 1):
        for m in MD_LINK.finditer(line):
            url = m.group(2)
            if url.startswith(SKIP_SCHEMES):
                if url.lower().startswith("file:"):
                    n_fileurl += 1          # 只统计，不判定（见 SKIP_SCHEMES 的说明）
                continue
            n_links += 1
            path_part = url.split("#", 1)[0]
            if not path_part:
                continue
            tgt = os.path.normpath(os.path.join(base, path_part.replace("/", os.sep)))
            if not os.path.exists(tgt):
                bad.append((i, url))
    return n_links, bad, n_fileurl


def check():
    fails = []
    n_links = 0
    n_files = 0
    n_bad = 0
    n_fileurl = 0

    for p in sorted(iter_markdown()):
        rel = os.path.relpath(p, ROOT).replace(os.sep, "/")
        nl, bad, nfile = scan_file(p)
        n_files += 1
        n_links += nl
        n_fileurl += nfile
        for i, url in bad:
            n_bad += 1
            fails.append("[FAIL][LOCAL_LINKS_RESOLVE] %s:%d -> %s" % (rel, i, url))

    if n_links < FLOOR:
        fails.append("[FAIL][FLOOR] 只扫到 %d 条本地链接（下限 %d）—— 检查器可能空转"
                     % (n_links, FLOOR))

    print("扫描 markdown = %d 个 | 本地相对链接 = %d 条 | 失效 = %d 条"
          % (n_files, n_links, n_bad))
    print("  （另有 file:// 绝对路径链接 %d 条，不判定：绝对路径不是仓库不变量）" % n_fileurl)
    for m in fails:
        print("  " + m)
    return 1 if fails else 0


SELFTEST_CASES = [
    # (名称, 源文件相对路径, 变更函数, 期望是否 FAIL)
    ("注入本地死链", "docs/README.md",
     lambda s: s + "\n[dead](__no_such_file_exists__.md)\n", True),
    ("注入锚点死链（路径部分仍须存在）", "docs/README.md",
     lambda s: s + "\n[dead](__no_such_file_exists__.md#sec)\n", True),
    ("行内代码里的「链接」不算（防假阳性）", "docs/README.md",
     lambda s: s + "\n套用写法 `[x](__no_such_file_exists__.md)` 说明陷阱。\n", False),
    ("多反引号嵌套里的「链接」不算（第 72 轮二次实测的误报源）", "docs/README.md",
     lambda s: s + "\n举例写法 " + "```" + " `[x](__no_such_file_exists__.md)` "
     + "```" + " 说明陷阱。\n", False),
    ("代码串**之后**的真链接仍须抓到（防剥除过度）", "docs/README.md",
     lambda s: s + "\n正文 `code` 之后 [dead](__no_such_file_exists__.md)\n", True),
    ("围栏代码块里的「链接」不算", "docs/README.md",
     lambda s: s + "\n```\n[x](__no_such_file_exists__.md)\n```\n", False),
    ("http 外链不算", "docs/README.md",
     lambda s: s + "\n[ext](https://example.com/__no_such_file_exists__.md)\n", False),
    # ⚠ file:// 是绝对路径，拼到文档目录上必然不存在 —— 第 78 轮实测 327 条全误报。
    #   这两条用例钉住「绝对路径不参与相对解析」这个口径。
    ("file:// 绝对路径不算本地相对链接", "docs/README.md",
     lambda s: s + "\n[abs](file:///e:/__no_such_file_exists__.md)\n", False),
    ("file:// 指向仓库内不存在的文件也不判定", "docs/README.md",
     lambda s: s + "\n[abs](file:///e:/source_code/Vector_312/Vector/__no_such_exists__.cpp#L1)\n", False),
]


def selftest():
    global _OVERRIDE
    ok = 0
    total = 0
    for name, rel, fn, want_fail in SELFTEST_CASES:
        total += 1
        _OVERRIDE = {}
        p = os.path.join(ROOT, rel.replace("/", os.sep))
        if not os.path.exists(p):
            # 目标文件不存在时改成注入到 README.md
            rel = "README.md"
            p = os.path.join(ROOT, rel)
        _OVERRIDE[rel] = fn(read(p))
        # ⚠ 只扫被注入的这一个文件（隔离语料噪声，见 scan_file 的说明）
        _nl, bad, _nf = scan_file(p)
        _OVERRIDE = {}
        got_fail = len(bad) > 0
        status = "OK " if got_fail == want_fail else "!! "
        if got_fail == want_fail:
            ok += 1
        diag = ("命中 " + ", ".join("L%d->%s" % (i, u) for i, u in bad[:3])) if bad else ""
        print("  %s %-34s want_fail=%-5s got=%-5s %s"
              % (status, name, want_fail, got_fail, diag))
    print("自检：%d/%d 通过" % (ok, total))
    return 0 if ok == total else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    return check()


if __name__ == "__main__":
    sys.exit(main())
