# -*- coding: utf-8 -*-
"""
模块逻辑适配扫描器（第 86 轮新增，报告型脚本，**故意不叫 `_audit_*.py`**，
避免被 `tools/run_all_checks.sh` 的 glob 自动纳管）。

回答的问题：**每个模块当前采用的并发 / 派发原语，是否与它的真实语义匹配？**

## 判据

| 编号 | 级别 | 判据 |
|------|------|------|
| R1 | **FAIL** | **持 GIL 的阻塞调用**。在 `py_*.cpp`（Python 导出层）里调用了阻塞符号，却**不在** `Py_BEGIN_ALLOW_THREADS .. Py_END_ALLOW_THREADS` 区间内 ⇒ 该调用期间**整个 CPython 解释器停摆**（收包线程里的 Python 回调、其它插件线程、engine 事件全部饿死）。 |
| R2 | INFO | **固定步长轮询**：函数体内 `for` / `while` + `sleep_for(字面量)` 且同函数无条件变量等待。仅列出，需人工定性（收包线程的「自旋 + 退避」合法）。 |

## 判定「阻塞符号」与「函数定义头」的消歧规则（全部是踩出来的）

1. **同名跨类污染**：`instance` / `push` / `clear` 这类成员名在多个类里重名，按**裸名**匹配会把
   「获取单例」判成阻塞。⇒ 传递闭包**只允许在 `.cpp` 内部链接函数间**进行。
2. **内层辅助的 GIL 责任在调用方**：`prism_wait_cmd_response()` 自身不在 GIL 区间内，但它
   **所有调用点都在区间内**（工程契约：注释明写「必须在 Py_BEGIN_ALLOW_THREADS 块内调用」）。
   ⇒ 「有调用点且全部位于 GIL 区间内」的函数视为已正确封装，跳过。
3. **定义头识别必须用「`(` 前最后一个标识符」**，不能用「返回类型 + 名字」正则：限定名
   `bool Foo::Bar(` 里名字前有 `::`，正则跳过不了 ⇒ 定义头识别失败 ⇒ `enclosing` 退化成 None
   ⇒ **整条调用链静默漏报**（实测漏掉 `StructureRequestManager::Request` 的全部下下游）。
4. **定义头必须先是「语句起始」**：多行表达式的**续行**（`.empty()) {`、`&& v.isMember() {`）
   形如 `X(...) {`，会被误判成定义头 ⇒ 库方法名（`c_str`/`string`/`isMember`）混进阻塞集
   ⇒ 假阳性爆炸（实测 226 条 / 48 秒）。⇒ 三重约束：行首字符须为标识符、前一非空行须是
   语句边界、`(` 须做**括号配平**且 `{` 紧随 `)`（同行或紧邻下一非空行）。
5. **向内嵌第三方排除**：`Network/httplib.*`、`Core/stb_*.h` 直接躺在源码目录里（册 10 的
   已知污染源），必须按文件名排除，不能只靠 `include/` 目录。

正确逻辑的既有范式：`py_prism_game.cpp:1292`（`Py_BEGIN_ALLOW_THREADS` 包住 `NeoPlaceNbtBlock`）。

## 用法

    python tools/module_logic_scan.py              # 正式检查
    python tools/module_logic_scan.py --selftest   # 阳性对照

退出码：0 = R1 为空；1 = 有 R1 命中。
"""

import bisect
import os
import re
import sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPORT = os.path.join(ROOT, "tools", "_module_logic_report.txt")

# 只扫自有源码
EXCLUDE_DIRS = {"build", "x64", "build_tools", "third_party", ".workbuddy", "_migration",
                "_comment_backup", "_comment_backup_2",
                "__pycache__", "tooldelta_framework", "plugin-dev-guide"}
EXCLUDE_PATH_PREFIX = ("application/include", "third_party/")
# 直接躺在源码目录里的内嵌第三方（册 10 已知污染源）
EXCLUDE_BASENAMES = {"httplib.h", "httplib.cc", "httplib.cpp", "httplib.hpp"}
EXCLUDE_BASENAME_PREFIX = ("stb_",)

SRC_EXT = {".cpp", ".cc", ".cxx", ".h", ".hpp"}
CPP_EXT = {".cpp", ".cc", ".cxx"}

RE_BLOCK_PRIM = re.compile(
    r"\b(?:wait_for|wait_until|sleep_for|sleep_until)\s*\("
    r"|(?:\.|->)\s*wait\s*\("
)
RE_CV_WAIT = re.compile(r"\b(?:wait_for|wait_until)\s*\(|(?:\.|->)\s*wait\s*\(")
RE_SLEEP_LIT = re.compile(r"sleep_for\s*\(\s*(?:std::chrono::\w+\s*\(\s*)?\d+")

RE_GIL_BEGIN = re.compile(r"\bPy_BEGIN_ALLOW_THREADS\b")
RE_GIL_END = re.compile(r"\bPy_END_ALLOW_THREADS\b")

RE_IDENT_CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
RE_IDENT_ALL = re.compile(r"[A-Za-z_]\w*")
RE_HEAD_START = re.compile(r"^[ \t]*[A-Za-z_~]")          # 行首须是标识符（排除续行/`}`/空行）
RE_TRAIL_BRACE = re.compile(                              # `)` 之后到 `{` 之间允许的尾巴
    r"^\s*(?:const\s*)?(?:noexcept\s*)?(?:override\s*)?(?:final\s*)?(?:->[^{;]*)?\{"
)

KEYWORDS = {"if", "for", "while", "switch", "catch", "do", "else", "return",
            "sizeof", "decltype", "alignof", "static_assert", "throw", "new", "delete"}


# ---------------------------------------------------------------------------
# 词法预处理
# ---------------------------------------------------------------------------
def strip_comments_and_strings(src: str) -> str:
    """把注释与字符串字面量替换为等长空格（**保留换行与长度**，以便同索引回读原文/行号）。"""
    out = []
    i, n = 0, len(src)
    state = None  # None | 'line' | 'block' | 'str' | 'chr'
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if state is None:
            if c == "/" and nxt == "/":
                state = "line"; out.append("  "); i += 2; continue
            if c == "/" and nxt == "*":
                state = "block"; out.append("  "); i += 2; continue
            if c == '"':
                state = "str"; out.append(" "); i += 1; continue
            if c == "'":
                state = "chr"; out.append(" "); i += 1; continue
            out.append(c); i += 1; continue
        if c == "\n":
            out.append("\n")
            if state == "line":
                state = None
            i += 1
            continue
        if state == "block" and c == "*" and nxt == "/":
            state = None; out.append("  "); i += 2; continue
        if (state in ("str", "chr")) and c == "\\":
            out.append("  "); i += 2; continue
        if state == "str" and c == '"':
            state = None
        elif state == "chr" and c == "'":
            state = None
        out.append(" "); i += 1
    return "".join(out)


def iter_self_sources():
    """产出 (相对路径, 原文, 去注释文本) —— 仅自有源码。"""
    for dirpath, dirnames, filenames in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if os.path.splitext(fn)[1].lower() not in SRC_EXT:
                continue
            if fn in EXCLUDE_BASENAMES or fn.startswith(EXCLUDE_BASENAME_PREFIX):
                continue
            full = os.path.join(dirpath, fn)
            rel = os.path.relpath(full, ROOT).replace("\\", "/")
            if rel.startswith(EXCLUDE_PATH_PREFIX):
                continue
            try:
                raw = open(full, "rb").read().decode("utf-8", "replace")
            except OSError:
                continue
            yield rel, raw, strip_comments_and_strings(raw)


# ---------------------------------------------------------------------------
# 解析：函数定义头
# ---------------------------------------------------------------------------
def func_head_name(lines, idx):
    """若 idx 行开启一个**函数定义**，返回函数名；否则 None。

    三重约束（缺一条就会假阳性爆炸或静默漏报，逐条见模块 docstring）：
      (b) 行首须是标识符 —— 排除续行（`.empty()) {`）、`}`、空行；
      (c) 前一非空行须是**语句边界**（`;` `{` `}` `#...` / `public:` 之类）；
      (a) `(` 做**括号配平**，`{` 必须紧随 `)`（同行或紧邻下一非空行）；
      函数名 = `(` 前最后一个标识符，且其所在词序列不得含控制关键字。
    """
    if not RE_HEAD_START.match(lines[idx]):
        return None

    j = idx - 1
    while j >= 0 and not lines[j].strip():
        j -= 1
    if j >= 0:
        prev = lines[j].rstrip()
        boundary = (prev == "" or prev.startswith("#") or prev[-1] in ";{}")
        # `public:` / `private:` / `case X:` 也算边界，但 `Foo::` 不算
        if not boundary and prev.endswith(":") and not prev.endswith("::"):
            boundary = True
        if not boundary:
            return None

    text = ""
    for k in range(idx, min(idx + 24, len(lines))):
        text += lines[k] + "\n"

        pi = text.find("(")
        if pi == -1:
            if text.find(";") != -1 or text.find("{") != -1 or text.find("}") != -1:
                return None
            continue

        depth, ri = 0, -1
        for ci in range(pi, len(text)):
            c = text[ci]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    ri = ci
                    break
        if ri == -1:
            if text.find(";") != -1 or text.find("}") != -1:
                return None
            continue

        after = text[ri + 1:]
        head = text[:pi]
        toks = RE_IDENT_ALL.findall(head)
        if not toks or any(t in KEYWORDS for t in toks):
            return None

        if RE_TRAIL_BRACE.match(after):
            return toks[-1]
        if after.strip() == "":                      # Allman：`)` 独占行尾
            nxt = k + 1
            while nxt < len(lines) and not lines[nxt].strip():
                nxt += 1
            if nxt < len(lines) and lines[nxt].lstrip().startswith("{"):
                return toks[-1]
        return None
    return None


def build_defheads(lines):
    """一次扫描得到 [line_idx, ...]（升序）与对应函数名 —— 避免 enclosing 退化成 O(n^2)。"""
    idxs, names = [], []
    for i in range(len(lines)):
        n = func_head_name(lines, i)
        if n and n not in KEYWORDS:
            idxs.append(i)
            names.append(n)
    return idxs, names


def enclosing_function_name(defheads, idx):
    """二分查找 idx 之前最近的定义头。"""
    idxs, names = defheads
    pos = bisect.bisect_right(idxs, idx) - 1
    return names[pos] if pos >= 0 else None


def called_names(lines, defheads, i):
    """第 i 行里出现的「被调用标识符」集合。

    ⚠ 定义头行里 `{` 之前的标识符是**声明**，必须剔除，否则导出函数会把自己算成调用者。
    ⚠ `new X()` 里的 X 是**类型名**不是调用，必须剔除，否则惰性单例构造
      （`new TimeoutWatchService()`）会把类型名塞进阻塞集。
    """
    idxs, _ = defheads
    line = lines[i]
    if i in set(idxs):
        bi = line.find("{")
        if bi == -1:
            return set()
        line = line[bi + 1:]
    line = re.sub(r"\bnew\s+[A-Za-z_][\w:]*\s*", "new ", line)
    return {n for n in RE_IDENT_CALL.findall(line) if n not in KEYWORDS}


def gil_ranges(lines):
    """同文件内 Py_BEGIN_ALLOW_THREADS..Py_END_ALLOW_THREADS 的行号区间。"""
    spans, start = [], None
    for i, line in enumerate(lines):
        if start is None and RE_GIL_BEGIN.search(line):
            start = i
        if start is not None and RE_GIL_END.search(line):
            spans.append((start, i))
            start = None
    return spans


def parse_sources(sources):
    """统一预解析：每文件 -> {rel, lines, raw_lines, defheads, gilspans}。"""
    out = []
    for rel, raw, masked in sources:
        lines = masked.splitlines()
        out.append({
            "rel": rel,
            "lines": lines,
            "raw_lines": raw.splitlines(),
            "defheads": build_defheads(lines),
            "gil": gil_ranges(lines),
        })
    return out


def in_gil(spans, i):
    return any(a <= i <= b for a, b in spans)


# ---------------------------------------------------------------------------
# 判据实现
# ---------------------------------------------------------------------------
def collect_blocking_functions(files, rounds=4):
    """返回 (阻塞符号集, 因重名被剔除的名字表)。

    阻塞符号集 = 全库直接含阻塞原语者 ∩ 唯一名 ∪ **仅 .cpp 内部**的传递调用者（同样限唯一名）。

    ⚠ **唯一名过滤只作用于「传递加入」，不作用于「直接证据」**：
      `parse` / `getLocalPlayer` / `empty` 这类重名名字**自身定义体并不含阻塞原语**，
      它们是被传递闭包传染进来的，必须挡住（否则扩散到整张调用图，实测 401 个符号 / 81 条假阳性）；
      而 `StructureRequestManager::Request` 定义体**真的**含 `cv.wait_for` —— 那是硬证据，
      即便重名也要保留，否则它的下游（`RequestStructure` / `GetBlockEntityNBT`）会**静默漏报**。
    ⚠ 传递闭包限定 `.cpp`：头文件里的类成员名跨类重名，参与传递会把「获取单例」判成阻塞。
    ⚠ rounds 必须 ≥ 实际最长调用链：实测
      `run_item_stack_txn → drop_item_from_hotbar_impl → DropItemFromHotBar` 是 3 跳。
    """
    counts = defaultdict(int)
    for f in files:
        for n in f["defheads"][1]:
            counts[n] += 1
    uniq = {n for n, c in counts.items() if c == 1}

    raw_direct, pairs = set(), []
    for f in files:
        for i, line in enumerate(f["lines"]):
            fn = enclosing_function_name(f["defheads"], i)
            if not fn:
                continue
            if RE_BLOCK_PRIM.search(line):
                raw_direct.add(fn)
            ns = called_names(f["lines"], f["defheads"], i)
            if ns:
                pairs.append((fn, ns, f["rel"]))

    blocking = set(raw_direct)          # 直接证据：不因重名剔除
    for _ in range(rounds):
        grew = False
        for fn, ns, rel in pairs:
            if fn in blocking or fn not in uniq:
                continue                # 只有唯一名能通过传递加入（防重名传染）
            if os.path.splitext(rel)[1].lower() not in CPP_EXT:
                continue
            if ns & blocking:
                blocking.add(fn)
                grew = True
        if not grew:
            break
    dup_direct = sorted(n for n in raw_direct if n not in uniq)
    return blocking, dup_direct


def collect_call_sites(files):
    """被调用名 -> [该调用点是否在 GIL 区间内, ...]（用于识别「内层辅助」）。"""
    sites = defaultdict(list)
    for f in files:
        base = os.path.basename(f["rel"])
        if not base.startswith("py_") or os.path.splitext(base)[1].lower() not in CPP_EXT:
            continue
        for i, _ in enumerate(f["lines"]):
            for n in called_names(f["lines"], f["defheads"], i):
                sites[n].append(in_gil(f["gil"], i))
    return sites


def is_safe_helper(fn, call_sites):
    """内层辅助：有调用点、且**所有**调用点都在 GIL 区间内 ⇒ 阻塞已被调用方正确封装。"""
    sites = call_sites.get(fn)
    return bool(sites) and all(sites)


def collect_self_releasing(files, blocking):
    """自身在**函数体内**释放 GIL 的函数（其阻塞调用被自己的 ALLOW_THREADS 区间包住）。

    ⚠ 与 `is_safe_helper` 互补，两者覆盖两种合法的封装方向：
      * `prism_wait_cmd_response` —— 自身裸调，**调用方**负责释放（契约写在注释里）；
      * `prism_structure_read`   —— **自身**在体内 `Py_BEGIN_ALLOW_THREADS` 包住
        `RequestStructure`，调用方无需再释放。
      缺这条判据时，后者的 5 个调用点会被全部误报（实测）。
    """
    out = set()
    for f in files:
        idxs, names = f["defheads"]
        for pos, (start, name) in enumerate(zip(idxs, names)):
            end = idxs[pos + 1] - 1 if pos + 1 < len(idxs) else len(f["lines"]) - 1
            body = "\n".join(f["lines"][start:end + 1])
            # 条件释放：体内同时有 `PyGILState_Check()` 与 `Py_BEGIN_ALLOW_THREADS`
            # （典型是 `SleepNoGil` 这类「有 GIL 就先放掉、原生线程直接跑」的辅助），
            # 两条路径都不会持 GIL 阻塞，整函数视为已封装。
            if "PyGILState_Check" in body and "Py_BEGIN_ALLOW_THREADS" in body:
                out.add(name)
                continue
            spans = [(a, b) for a, b in f["gil"] if a >= start and b <= end]
            if not spans:
                continue
            for i in range(start, end + 1):
                if not in_gil(spans, i):
                    continue
                if called_names(f["lines"], f["defheads"], i) & blocking:
                    out.add(name)
                    break
    return out


# 人工豁免标记：判定确实在无 GIL 的上下文里跑（如 job_submit 的 worker lambda），
# 在调用行加这个注释即可跳过 R1 —— 只用于「扫描器看不到执行线程」的情形。
ALLOW_GIL_MARKER = "allow-gil-blocking"


def check_gil_blocking(files, blocking, call_sites, self_rel):
    """R1：py_*.cpp 里调用阻塞符号却不在 GIL 释放区间内。

    排除三类「看似命中、实则已封装」的情形：
      * 调用点本身在 `Py_BEGIN_ALLOW_THREADS` 区间内；
      * 所在函数是「调用方负责释放」的内层辅助（`is_safe_helper`）；
      * 被调用符号自己就在体内释放 GIL（`self_rel`）。
    """
    hits = []
    for f in files:
        base = os.path.basename(f["rel"])
        if not base.startswith("py_") or os.path.splitext(base)[1].lower() not in CPP_EXT:
            continue
        for i, line in enumerate(f["lines"]):
            if in_gil(f["gil"], i):
                continue
            if ALLOW_GIL_MARKER in f.get("raw_lines", f["lines"])[i]:
                continue
            fn = enclosing_function_name(f["defheads"], i)
            if fn and is_safe_helper(fn, call_sites):
                continue
            # 所在函数自己做了条件释放（如 BuildStrip 的 PyGILState_Check 分支），
            # 它内部的阻塞调用已被该函数处理，不再逐条报。
            if fn and fn in self_rel:
                continue
            for name in called_names(f["lines"], f["defheads"], i):
                if name in blocking and name not in self_rel:
                    hits.append((f["rel"], i + 1, name, fn))
    return hits


def check_poll_loops(files):
    """R2（INFO）：for/while + sleep_for(字面量)，且同函数无任何条件变量等待。"""
    cv_funcs = set()
    for f in files:
        for i, line in enumerate(f["lines"]):
            if RE_CV_WAIT.search(line):
                fn = enclosing_function_name(f["defheads"], i)
                if fn:
                    cv_funcs.add(fn)

    found = []
    for f in files:
        for i, line in enumerate(f["lines"]):
            if not re.search(r"\b(?:for|while)\s*\(", line):
                continue
            for k in range(i, min(i + 7, len(f["lines"]))):
                if not RE_SLEEP_LIT.search(f["lines"][k]):
                    continue
                fn = enclosing_function_name(f["defheads"], i)
                if fn and fn in cv_funcs:
                    break
                found.append((f["rel"], i + 1, fn))
                break
    return found


# ---------------------------------------------------------------------------
# 阳性对照
# ---------------------------------------------------------------------------
SELFTEST_FILES = [
    ("application/Core/core.cpp", """\
#include <thread>
void NeoWaitSomething(int ms) {
    g_cv.wait_for(lk, std::chrono::milliseconds(ms));
}
int AddOne(int x) { return x + 1; }
static void TxnHelper() { NeoWaitSomething(100); }
// Allman 风格 + 长签名：`{` 落在签名后第 9 行（回归反例：漏报源）
bool DeepChain(int a,
               int b,
               int c,
               int d,
               int e,
               int f,
               int g,
               int h)
{
    NeoWaitSomething(10);
    return a + b + c + d + e + f + g + h > 0;
}
// 限定名定义（回归反例：`bool Foo::Bar(` 曾让整条链漏报）
bool Widget::Qualified(int q) {
    NeoWaitSomething(5);
    return q > 0;
}
void HigherLevel() { TxnHelper(); }
class Widget {
public:
    static Widget& instance() {
        static Widget* p = new Widget();
        return *p;
    }
    void spin() { NeoWaitSomething(50); }
};
// 多行表达式续行（回归反例：曾把 empty/c_str 误判成函数定义头）
int ContLine(Json::Value& v) {
    if (!v
        .empty()) {
        return 1;
    }
    return 0;
}
"""),
    ("application/Python/py_ok.cpp", """\
static PyObject* py_ok(PyObject*, PyObject*) {
    int r = 0;
    Py_BEGIN_ALLOW_THREADS
    NeoWaitSomething(200);
    Py_END_ALLOW_THREADS
    return PyLong_FromLong(r);
}
// 内层辅助：自身裸调，但所有调用点都在区间内 ⇒ 应视为已封装
void wait_inner() { NeoWaitSomething(30); }
static PyObject* py_caller(PyObject*, PyObject*) {
    Py_BEGIN_ALLOW_THREADS
    wait_inner();
    Py_END_ALLOW_THREADS
    return Py_None;
}
// 自身释放 GIL 的内层辅助：调用点不在区间内也不该命中（回归反例）
int wait_self(int ms) {
    int r = 0;
    Py_BEGIN_ALLOW_THREADS
    r = NeoWaitSomething(ms);
    Py_END_ALLOW_THREADS
    return r;
}
static PyObject* py_caller2(PyObject*, PyObject*) {
    int v = wait_self(10);
    return PyLong_FromLong(v);
}
"""),
    ("application/Python/py_bad.cpp", """\
static PyObject* py_bad(PyObject*, PyObject*) {
    HigherLevel();
    NeoWaitSomething(300);
    return Py_None;
}
static PyObject* py_clean(PyObject*, PyObject*) {
    Widget::instance();
    return PyLong_FromLong(AddOne(1));
}
"""),
]


def run_selftest():
    srcs = [(rel, raw, strip_comments_and_strings(raw)) for rel, raw in SELFTEST_FILES]
    files = parse_sources(srcs)
    blocking, _dropped = collect_blocking_functions(files)
    sites = collect_call_sites(files)
    self_rel = collect_self_releasing(files, blocking)
    hits = check_gil_blocking(files, blocking, sites, self_rel)

    bad = sorted(h[1] for h in hits if h[0].endswith("py_bad.cpp"))
    checks = [
        ("NeoWaitSomething 应命中", any(h[2] == "NeoWaitSomething" for h in hits)),
        ("HigherLevel 传递应命中", any(h[2] == "HigherLevel" for h in hits)),
        ("TxnHelper 应经同 .cpp 传递进入阻塞集", "TxnHelper" in blocking),
        ("Allman 长签名定义头应被识别（DeepChain）", "DeepChain" in blocking),
        ("限定名定义头应被识别（Qualified）", "Qualified" in blocking),
        ("多行续行不应被当成定义头（empty）", "empty" not in blocking),
        ("py_bad.cpp 命中行应为 [2, 3]", bad == [2, 3]),
        ("非阻塞 AddOne 不应命中", not any(h[2] == "AddOne" for h in hits)),
        ("惰性单例 instance 不应命中", not any(h[2] == "instance" for h in hits)),
        ("py_ok.cpp 不应命中（含内层辅助 wait_inner）",
         not any(h[0].endswith("py_ok.cpp") for h in hits)),
    ]
    ok = True
    for label, passed in checks:
        if not passed:
            print(f"  自检失败：{label}")
            ok = False
    print(f"  自检{'通过' if ok else '失败'}：阻塞集 {sorted(blocking)}；命中 "
          f"{[(os.path.basename(h[0]), h[1], h[2]) for h in hits]}")
    return 0 if ok else 1


# ---------------------------------------------------------------------------
def main():
    if "--selftest" in sys.argv:
        return run_selftest()

    files = parse_sources(iter_self_sources())
    blocking, dropped = collect_blocking_functions(files)
    sites = collect_call_sites(files)
    self_rel = collect_self_releasing(files, blocking)
    r1 = check_gil_blocking(files, blocking, sites, self_rel)
    r2 = check_poll_loops(files)

    lines = []
    lines.append("模块逻辑适配扫描报告（tools/module_logic_scan.py）")
    lines.append("=" * 66)
    lines.append(f"扫描自有源文件：{len(files)} 个")
    lines.append(f"阻塞符号集（直接证据 + 唯一名传递）：{len(blocking)} 个")
    lines.append(f"其中重名但含阻塞原语（硬证据，保留）：{len(dropped)} 个"
                 + (f"（{' '.join(dropped[:12])}{' ...' if len(dropped) > 12 else ''}）"
                    if dropped else ""))
    lines.append("")
    lines.append(f"[R1] 持 GIL 的阻塞调用（FAIL 级）：{len(r1)} 条")
    for rel, ln, name, func in sorted(r1):
        lines.append(f"      {rel}:{ln}  调用 {name}()  位于 {func}()")
    lines.append("")
    lines.append(f"[R2] 固定步长轮询（INFO 级，需人工定性）：{len(r2)} 条")
    for rel, ln, func in sorted(set(r2)):
        lines.append(f"      {rel}:{ln}  {func}()")
    lines.append("")
    lines.append(f"结论：{'PASS' if not r1 else 'FAIL'}（R1 = {len(r1)}）")

    text = "\n".join(lines)
    print(text)
    with open(REPORT, "w", encoding="utf-8") as f:
        f.write(text + "\n")
    return 1 if r1 else 0


if __name__ == "__main__":
    sys.exit(main())
