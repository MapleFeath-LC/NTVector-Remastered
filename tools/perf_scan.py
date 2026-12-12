# -*- coding: utf-8 -*-
"""
性能反模式扫描器（第 87 轮新增）。

**报告型脚本，故意不叫 `_audit_*.py`** —— 否则会被 `tools/run_all_checks.sh`
的 glob 自动纳管，退 1 就会染红全量门禁（册 10 / 第 83 轮 `deadcode_scan.py` 先例）。

回答的问题：**全项目的 C++ 代码里，还有哪些「可静态判定 + 真实成本可说明」的性能反模式？**

## 判据

| 编号 | 级别 | 判据 | 为什么它是成本 |
|------|------|------|----------------|
| P1 | WARN | **按值传递大对象参数，且函数体内没有 `std::move(该参数)`** | 按值传递本身是合法的 *sink* 惯用法（调用方 `std::move` 进来，零拷贝）。但**体内若不 move，就是白拷一次**：每次调用复制整个 string / vector / map。 |
| P2 | WARN | **返回 `const` 限定的容器值类型**（`const std::vector<T> f()`） | `const` 返回值**阻止调用方移动构造**（C++11 起是反模式）：`auto v = f();` 退化为拷贝。 |
| P3 | WARN | **循环体内 `std::endl`** | `endl` 每轮 `flush()` = 一次系统调用；循环内等于把 N 次写合并优势全抹掉。 |
| P4 | INFO | **循环体内向 `std::string` 追加**（`+=` / `.append(` / `.push_back(`） | 未 `reserve` 时反复扩容（几何增长，但每轮都可能有拷贝）；`+=` 在累加循环里可能是 O(n²)。 |
| P5 | INFO | **热路径函数体内的堆分配**（`new` / `make_shared` / `make_unique` / `::operator new`） | 每包 / 每 tick 一次分配 = 每帧一次 malloc/free。 |

## 消歧规则（全部是踩出来的）

1. **必须剥注释再匹配**：`Crypto/ZlibCompress.h:10` 的 `Compress(std::vector<uint8_t> data)`
   实际躺在 `/* ... */` 里（真正的定义在第 75 行，签名是 `const&`）。
   grep 不剥注释 ⇒ 会报一个**根本不存在的**性能问题。
2. **P1 必须排除 sink 惯用法**：`Tag::FromString(std::string value)` 体内有 `std::move(value)`、
   `ConnectInstance(..., std::string chain, ...)` 构造函数初始化列表里 `std::move(chain)` ——
   这些是**零拷贝**的正确写法，不能报。
3. **P1 必须排除指针参数**：`std::vector<uint8_t>* out` 含 `*` 不是按值传递。
4. **P1 必须排除 `const&` / `&` / `&&`**：那本来就是引用传递。
5. **P2 判定必须落在「返回类型」上**：`const std::string empty = ...` 是**局部变量**，
   `MCPFileSystem::Open()` 的 `const std::vector<uint8_t>` 才是**返回类型**（区别是类型后是否
   直接跟函数名 + `(`）。
6. **P3 必须循环体感知**：循环外的单次 `endl`（如日志表头、错误路径 `std::cerr`）不是问题。
7. **排除内嵌第三方**：`Network/httplib.*`、`Core/stb_*.h` 直接躺在源码目录（册 10 已知污染源）。

## 用法

    python tools/perf_scan.py              # 正式扫描（写 tools/_perf_scan_report.txt）
    python tools/perf_scan.py --selftest   # 阳性对照

退出码：0 = 扫描完成（报告型，不判红）；--selftest 时 0 = 全部断言通过。
"""

import bisect
import os
import re
import sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPORT = os.path.join(ROOT, "tools", "_perf_scan_report.txt")

# ---- 扫描范围（与 module_logic_scan.py 完全一致，避免两套口径）--------------
EXCLUDE_DIRS = {"build", "x64", "build_tools", "third_party", ".workbuddy", "_migration",
                "__pycache__", "tooldelta_framework", "plugin-dev-guide"}
EXCLUDE_PATH_PREFIX = ("application/include", "third_party/")
EXCLUDE_BASENAMES = {"httplib.h", "httplib.cc", "httplib.cpp", "httplib.hpp"}
EXCLUDE_BASENAME_PREFIX = ("stb_",)

SRC_EXT = {".cpp", ".cc", ".cxx", ".h", ".hpp"}

# 大对象类型（按值传递 / 返回时才构成成本）
RE_BIG_TYPE = re.compile(
    r"\b(?:std::)?(?:string|wstring|vector|map|unordered_map|set|unordered_set|"
    r"list|deque|multimap|multiset)\b"
)
RE_RET_CONST_BIG = re.compile(
    r"^const\s+(?:std::)?(?:string|wstring|vector|map|unordered_map|set|unordered_set|"
    r"list|deque)\b"
)

RE_IDENT_ALL = re.compile(r"[A-Za-z_]\w*")
RE_IDENT_CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
RE_HEAD_START = re.compile(r"^[ \t]*[A-Za-z_~]")
RE_TRAIL_BRACE = re.compile(
    r"^\s*(?:(?:const|noexcept|override|final)\s+)*(?:->[^{;]*)?\{"
)

RE_ENDL = re.compile(r"\bstd::endl\b|<<\s*endl\b")
# ⚠ 只认 string 追加（`+=` / `.append(`）：`push_back` 是 vector 的摊还 O(1)，几乎总是必要的，
#   纳入会让报告炸到 300+ 条噪音（实测）。
RE_STR_APPEND = re.compile(r"(?:\+=|\.append\s*\()")
RE_HEAP_ALLOC = re.compile(
    r"(?<![\w:])(?:new\s+[A-Za-z_]|std::make_shared\s*<|std::make_unique\s*<|"
    r"malloc\s*\(|calloc\s*\(|realloc\s*\()"
)
RE_LOOP_HEAD = re.compile(r"\b(?:for|while)\s*\(")

KEYWORDS = {"if", "for", "while", "switch", "catch", "do", "else", "return",
            "sizeof", "decltype", "alignof", "static_assert", "throw", "new", "delete"}

# 热路径启发式（文件名 or 函数名）
HOT_FILES = {
    "ConnectInstance.cpp", "ConnectInstance.h", "CallbackManager.cpp", "NeoLib.cpp",
    "engine.cpp", "py_prism_game.cpp", "py_neolib.cpp", "raknet_wrapper.cpp",
    "PacketBuffer.h", "BinaryReader.h", "BinaryReader.cpp",
}
RE_HOT_NAME = re.compile(r"(?:Handle|Process|Send|Recv|Update|Tick|Serializ|Deserializ|on[A-Z])")
# 冷路径函数名：即便所在文件在 HOT_FILES 里，这些函数也只在启动/登录/加载时调一次，
# 标 HOT 会误导复核优先级（实测 `engine.cpp startUp` 的 8 个 string 参数被误标 HOT）。
RE_COLD_NAME = re.compile(
    r"(?:^|_)(?:startUp|Init|Initialize|Load|Save|Setup|Login|Logout|Clear|Reset|"
    r"Shutdown|Destroy|Close|Register|Unregister|Make|Build|Create|Parse|Open)", re.I)


# ---------------------------------------------------------------------------
# 词法预处理（与 module_logic_scan.py 同口径：等长掩码，保留换行）
# ---------------------------------------------------------------------------
def strip_comments_and_strings(src: str) -> str:
    """注释与字符串字面量 → 等长空格；保留换行与长度，便于同索引回读行号。"""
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
# 解析函数定义（头 + 参数表 + 函数体）
# ---------------------------------------------------------------------------
def func_head_name(lines, idx):
    """idx 行开启函数定义则返回名字，否则 None（三重约束，详见 module_logic_scan.py）。"""
    if not RE_HEAD_START.match(lines[idx]):
        return None
    j = idx - 1
    while j >= 0 and not lines[j].strip():
        j -= 1
    if j >= 0:
        prev = lines[j].rstrip()
        boundary = (prev == "" or prev.startswith("#") or prev[-1] in ";{}")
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
        if after.strip() == "":
            nxt = k + 1
            while nxt < len(lines) and not lines[nxt].strip():
                nxt += 1
            if nxt < len(lines) and lines[nxt].lstrip().startswith("{"):
                return toks[-1]
        return None
    return None


def build_defheads(lines):
    idxs, names = [], []
    for i in range(len(lines)):
        n = func_head_name(lines, i)
        if n and n not in KEYWORDS:
            idxs.append(i)
            names.append(n)
    return idxs, names


def match_delim(text, open_idx, oc, cc):
    """返回 text 中与 open_idx 处 oc 配对的 cc 下标；失败返回 -1。"""
    depth = 0
    for i in range(open_idx, len(text)):
        c = text[i]
        if c == oc:
            depth += 1
        elif c == cc:
            depth -= 1
            if depth == 0:
                return i
    return -1


def extract_funcs(lines):
    """产出每个函数定义：{name, line(1-based), ret_type, params, body, end_line}。

    body 是**原始文本**（含注释），便于 P4/P5 报原文；判定用 masked 文本另算。
    """
    defheads = build_defheads(lines)
    idxs, names = defheads
    out = []
    for pos, (idx, name) in enumerate(zip(idxs, names)):
        nxt = idxs[pos + 1] if pos + 1 < len(idxs) else len(lines)
        # 累积签名到第一个 `{`
        sig = ""
        brace_end = None
        for k in range(idx, min(nxt, idx + 24)):
            sig += lines[k] + "\n"
            bi = sig.find("{")
            if bi != -1:
                brace_end = k
                break
        if brace_end is None:
            continue
        pi = sig.find("(")
        if pi == -1 or pi > sig.find("{"):
            continue
        ri = match_delim(sig, pi, "(", ")")
        if ri == -1 or ri > sig.find("{"):
            continue
        ret_type = sig[:pi].strip()
        params = sig[pi + 1:ri]
        # 函数体：从 `{` 起配平
        body_lines = []
        depth = 0
        started = False
        done = False
        for k in range(brace_end, min(nxt + 1, len(lines))):
            line = lines[k]
            for c in line:
                if c == "{":
                    depth += 1; started = True
                elif c == "}":
                    depth -= 1
            body_lines.append(line)
            if started and depth == 0:
                done = True
                break
        if not done:
            continue
        out.append({
            "name": name,
            "line": idx + 1,
            "ret_type": ret_type,
            "params": params,
            "body": "\n".join(body_lines),
        })
    return out


def split_params(text):
    """按顶层逗号切参数表（模板 `<>` / 括号感知；`->` 的 `>` 不误减）。"""
    parts, depth, cur = [], 0, []
    for c in text:
        if c in "(<[{":
            depth += 1
        elif c in ")>]}":
            if depth > 0:
                depth -= 1
        if c == "," and depth == 0:
            parts.append("".join(cur)); cur = []
        else:
            cur.append(c)
    if cur:
        parts.append("".join(cur))
    return [p.strip() for p in parts if p.strip()]


def last_ident(param):
    """参数名 = 去掉默认值后最后一个标识符。"""
    p = param.split("=")[0].strip()
    ms = RE_IDENT_ALL.findall(p)
    return ms[-1] if ms else None


def is_hot(rel, name):
    if name and RE_COLD_NAME.search(name):
        return False
    return os.path.basename(rel) in HOT_FILES or bool(RE_HOT_NAME.search(name))


def count_calls(files):
    """函数名 -> 「调用点」出现次数（`->Name(` / `.Name(` / `Name(`，排除定义头行）。

    ⚠ 这是**必要维度**：零调用点的按值传参函数不构成性能问题（它是死代码，没有调用
      就没有拷贝）。实测 `ConnectInstance::WritePacket(std::string)` 全库 86 个
      `WritePacket` 调用里**没有一个**传 string ⇒ 该重载是死重载，不计成本。
    ⚠ 重名会高估（跨类同名成员合并计数），故只作**优先级参考**，不作判死依据。
    """
    cnt = defaultdict(int)
    for f in files:
        defhead_set = set(f["defheads"][0])
        for i, line in enumerate(f["lines"]):
            if i in defhead_set:
                bi = line.find("{")
                if bi == -1:
                    continue
                line = line[bi + 1:]
            # ⚠ lookbehind 必须排除 `.` / `>`（成员访问）但**保留 `::`**（限定名调用）——
            #   否则 `MinecraftClientDataUtils::GetClientData(...)` 会被漏计，
            #   报告里「调用点 0」的结论就不可信（实测 `GetClientData` 被误判为 0）。
            for m in re.finditer(
                r"(?:\.|->)\s*([A-Za-z_]\w*)\s*\(|(?<![\w.>])([A-Za-z_]\w*)\s*\(", line
            ):
                name = m.group(1) or m.group(2)
                if name:
                    cnt[name] += 1
    return cnt


# ---------------------------------------------------------------------------
# 判据
# ---------------------------------------------------------------------------
def check_p1(files, calls):
    """P1：按值传递大对象参数，且体内没有 std::move(该参数)。返回含调用点数的元组。"""
    hits = []
    for f in files:
        for fn in f["funcs"]:
            body = fn["body"]
            ncall = calls.get(fn["name"], 0)
            for raw in split_params(fn["params"]):
                if "&" in raw or "*" in raw or "const" in raw:
                    continue
                # `std::initializer_list<T>` 是**轻量视图**（指针 + 长度），按值传递是标准做法：
                # 里面的 `std::string` 只是类型实参，不等于整个 list 被拷贝（实测假阳性）。
                if "initializer_list" in raw:
                    continue
                if not RE_BIG_TYPE.search(raw):
                    continue
                pname = last_ident(raw)
                if not pname or pname in KEYWORDS:
                    continue
                # ⚠ lookbehind 必须只挡「标识符字符」，**不能挡 `:`** ——
                #   否则 `std::move(s)` 里的 `move` 因前缀 `::` 而被漏判，sink 惯用法
                #   会被误报成白拷贝（自检抓到过）。`remove(` 因前缀是字母仍被正确排除。
                if re.search(r"(?<![A-Za-z_0-9])move\s*\(\s*" + re.escape(pname) + r"\b", body):
                    continue
                hits.append((f["rel"], fn["line"], fn["name"], pname, raw,
                             is_hot(f["rel"], fn["name"]), ncall))
    return hits


def check_p2(files):
    """P2：返回 **const 限定的容器值类型**（引用返回不在内）。

    ⚠ 必须排除引用返回：`const std::string& GetCommand()` 返回的是**引用**，
      没有对象拷贝 ⇒ 不阻止 move，不是反模式（实测 3 条假阳性全来自这里）。
    """
    hits = []
    for f in files:
        for fn in f["funcs"]:
            rt = fn["ret_type"]
            if "&" in rt:                 # 引用返回：无拷贝，跳过
                continue
            if RE_RET_CONST_BIG.match(rt):
                hits.append((f["rel"], fn["line"], fn["name"], rt,
                             is_hot(f["rel"], fn["name"])))
    return hits


def loop_spans(lines, defheads):
    """收集所有 for/while 的行区间 (start,end)（用 brace 配平；单行/无花括号形式按语句尾）。"""
    spans = []
    for i, line in enumerate(lines):
        if not RE_LOOP_HEAD.search(line):
            continue
        # 找 `{`
        text = ""
        brace_line = None
        for k in range(i, min(i + 6, len(lines))):
            text += lines[k] + "\n"
            if "{" in text:
                brace_line = k
                break
            if ";" in text and "{" not in text:
                break
        if brace_line is None:
            spans.append((i, i))          # 无花括号（如 `while(...);`）—— 只算本行
            continue
        depth = 0
        started = False
        end = brace_line
        for k in range(brace_line, min(len(lines), brace_line + 4000)):
            for c in lines[k]:
                if c == "{":
                    depth += 1; started = True
                elif c == "}":
                    depth -= 1
            end = k
            if started and depth == 0:
                break
        spans.append((i, end))
    return spans


def in_any_span(spans, i):
    return any(a <= i <= b for a, b in spans)


def enclosing(f, i):
    """第 i 行所在函数名（二分）。"""
    idxs = f["defheads"][0]
    pos = bisect.bisect_right(idxs, i) - 1
    return f["names"][pos] if pos >= 0 else None


def check_p3(files):
    """P3：循环体内 std::endl。"""
    hits = []
    for f in files:
        spans = loop_spans(f["lines"], f["defheads"])
        for i, line in enumerate(f["lines"]):
            if not RE_ENDL.search(line):
                continue
            if in_any_span(spans, i):
                hits.append((f["rel"], i + 1, enclosing(f, i)))
    return hits


def check_p4(files):
    """P4（INFO）：**热路径**函数内、循环体中的 string 追加（`+=` / `.append(`）。"""
    hits = []
    for f in files:
        spans = loop_spans(f["lines"], f["defheads"])
        if not spans:
            continue
        for i, line in enumerate(f["lines"]):
            if not RE_STR_APPEND.search(line):
                continue
            if not in_any_span(spans, i):
                continue
            fn = enclosing(f, i)
            if is_hot(f["rel"], fn):
                hits.append((f["rel"], i + 1, fn))
    return hits


def check_p5(files):
    """P5（INFO）：热路径函数体内的堆分配。"""
    hits = []
    for f in files:
        for fn in f["funcs"]:
            if not is_hot(f["rel"], fn["name"]):
                continue
            for m in RE_HEAP_ALLOC.finditer(fn["body"]):
                hits.append((f["rel"], fn["line"], fn["name"], m.group(0)[:24]))
    return hits


def parse_sources(sources):
    out = []
    for rel, raw, masked in sources:
        lines = masked.splitlines()
        defheads = build_defheads(lines)
        out.append({
            "rel": rel, "raw": raw, "lines": lines,
            "defheads": defheads,
            "names": defheads[1],
            "funcs": extract_funcs(lines),
        })
    return out


# ---------------------------------------------------------------------------
# 阳性对照
# ---------------------------------------------------------------------------
SELFTEST_FILES = [
    ("application/Core/core.cpp", """\
#include <string>
#include <vector>
// P1 命中：按值传 string/vector，体内无 move
void slow(std::string s, std::vector<int> v) { use(s); use(v); }
// P1 不命中：sink 惯用法（体内 move）
void sink(std::string s) { store(std::move(s)); }
// P1 不命中：const&
void fast(const std::string& s, const std::vector<int>& v) { use(s); }
// P1 不命中：指针参数
void outparam(std::vector<unsigned char>* out) { fill(out); }
// P1 不命中：基础类型按值
void trivial(int x, double y) { use(x); }
// P1 不命中：initializer_list 是轻量视图（回归反例）
void tcomp(std::initializer_list<std::pair<std::string, int>> items) { use(items); }
// P2 命中：返回 const 容器
const std::vector<int> badret() { return g; }
// P2 不命中：引用返回（不是值返回，不阻止 move；回归反例）
const std::string& refret() { return g; }
// P2 不命中：局部 const 变量（不是返回类型）
int localvar() { const std::string empty = mk(); return (int)empty.size(); }
// P3 命中：循环内 endl
void loop_endl(int n) { for (int i = 0; i < n; i++) { std::cout << i << std::endl; } }
// P3 不命中：循环外 endl
void once() { std::cout << "head" << std::endl; }
// P3 不命中：循环内用 '\\n'
void loop_nl(int n) { for (int i = 0; i < n; i++) { std::cout << i << '\\n'; } }
// P1 回归反例：注释里的按值签名不能算（剥注释后应消失）
// void ghost(std::string s, std::vector<int> v) {}
"""),
]


def run_selftest():
    srcs = [(rel, raw, strip_comments_and_strings(raw)) for rel, raw in SELFTEST_FILES]
    files = parse_sources(srcs)
    calls = count_calls(files)
    p1 = check_p1(files, calls)
    p2 = check_p2(files)
    p3 = check_p3(files)

    p1_names = {h[2] for h in p1}
    p1_params = {(h[2], h[3]) for h in p1}
    checks = [
        ("P1 命中 slow(string,vector)", p1_names == {"slow"}),
        ("P1 不命中 sink（有 move）", "sink" not in p1_names),
        ("P1 不命中 const&", "fast" not in p1_names),
        ("P1 不命中指针参数", "outparam" not in p1_names),
        ("P1 不命中基础类型", "trivial" not in p1_names),
        ("P1 不命中 initializer_list", "tcomp" not in p1_names),
        ("P1 命中两个参数", ("slow", "s") in p1_params and ("slow", "v") in p1_params),
        ("P2 命中 badret", any(h[2] == "badret" for h in p2)),
        ("P2 不命中 refret（引用返回）", not any(h[2] == "refret" for h in p2)),
        ("P2 不命中 localvar（局部 const）", not any(h[2] == "localvar" for h in p2)),
        ("P3 命中 loop_endl", any(h[2] == "loop_endl" for h in p3)),
        ("P3 不命中 once（循环外）", not any(h[2] == "once" for h in p3)),
        ("P3 不命中 loop_nl（用 \\n）", not any(h[2] == "loop_nl" for h in p3)),
        ("P1 回归：注释里的签名不应命中（ghost）", "ghost" not in p1_names),
    ]
    ok = True
    for label, passed in checks:
        if not passed:
            print(f"  自检失败：{label}")
            ok = False
    print(f"  自检{'通过' if ok else '失败'}：P1={sorted(p1_names)} "
          f"P2={sorted(h[2] for h in p2)} P3={sorted(str(h[2]) for h in p3)}")
    return 0 if ok else 1


# ---------------------------------------------------------------------------
def main():
    if "--selftest" in sys.argv:
        return run_selftest()

    files = parse_sources(iter_self_sources())
    calls = count_calls(files)
    p1 = check_p1(files, calls)
    p2 = check_p2(files)
    p3 = check_p3(files)
    p4 = check_p4(files)
    p5 = check_p5(files)

    hot1 = [h for h in p1 if h[5] and h[6] > 0]
    dead1 = [h for h in p1 if h[6] == 0]
    lines = []
    lines.append("性能反模式扫描报告（tools/perf_scan.py，第 87 轮）")
    lines.append("=" * 70)
    lines.append(f"扫描自有源文件：{len(files)} 个，函数定义：{sum(len(f['funcs']) for f in files)} 个")
    lines.append("")
    lines.append(f"[P1] 按值传大对象参数且体内无 move（WARN）：{len(p1)} 条"
                 f"（有调用点的热路径 {len(hot1)} 条 / 零调用 {len(dead1)} 条（死代码，无成本））")
    for rel, ln, fn, pname, raw, hot, ncall in sorted(p1):
        tag = "DEAD" if ncall == 0 else ("HOT " if hot else "    ")
        lines.append(f"      {tag} {rel}:{ln}  {fn}()  参数: {raw}  [调用点 {ncall}]")
    lines.append("")
    lines.append(f"[P2] 返回 const 容器值类型（WARN）：{len(p2)} 条")
    for rel, ln, fn, rt, hot in sorted(p2):
        tag = "HOT " if hot else "    "
        lines.append(f"      {tag}{rel}:{ln}  {rt} {fn}(...)")
    lines.append("")
    lines.append(f"[P3] 循环体内 std::endl（WARN）：{len(p3)} 条")
    for rel, ln, fn in sorted(set(p3)):
        lines.append(f"      {rel}:{ln}  {fn}()")
    lines.append("")
    lines.append(f"[P4] 热路径循环体内字符串追加（INFO）：{len(p4)} 条")
    for rel, ln, fn in sorted(set(p4)):
        lines.append(f"      {rel}:{ln}  {fn}()")
    lines.append("")
    lines.append(f"[P5] 热路径函数体内堆分配（INFO）：{len(p5)} 条")
    for rel, ln, fn, what in sorted(set(p5)):
        lines.append(f"      {rel}:{ln}  {fn}()  {what}")
    lines.append("")
    lines.append("结论：扫描完成（报告型，不判红）。P1 热路径命中需优先复核。")

    text = "\n".join(lines)
    print(text)
    with open(REPORT, "w", encoding="utf-8") as f:
        f.write(text + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
