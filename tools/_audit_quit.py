# -*- coding: utf-8 -*-
"""优雅离服审计：三个入口（tools.quit_game / prism.quit / engine.quit）必须都落在
同一份实现 ClientInstance::quitGame() 上，且该实现必须严格按三段式顺序执行。

为什么需要这个检查器
------------------
「退出游戏」有**两种性质完全不同的做法**，混用会静默改变服务端行为：

  ① 就地拆线 —— disconnect() / client_instance.disconnect() / _client.disconnect()
     直接关掉 RakNet 连接。服务端看到的是**连接异常中断**（等价于客户端崩溃/拔网线）：
     它不会走 user_leave_game 分支，可能要等超时才清理该玩家。
  ② 优雅离服 —— 发 packet_disconnect(5) 告知对端「我要走了」，等它离开发送队列，
     再拆连接。服务端走的是**玩家主动离开**分支。

三份外部参考实现（prism / FFM / ToolDelta）的交集都是②的三段式，本工程据此新增
quitGame()。本检查器把「三段式的顺序与归属」钉死，防止后续重构时被合回①。

四条不变量
---------
  A. SINGLE_IMPL —— 三个 Python 入口都**只**调 ClientInstance::quitGame()，
     不得各自手搓 WritePacket(Disconnect) + disconnect()。判据落在函数体的字节范围内，
     不看名字（防止「改个名就绕过」）。

  B. ORDER —— quitGame() 的函数体里，三个动作的相对顺序必须是
        ① 构造并 Serializ() 一个 Disconnect（并 WritePacket 出去）
        ② 等 flush（hasPendingSendData 轮询 / sleep_for）
        ③ 调 disconnect() 拆线
     任意两步调换 = 静默错误：先拆线再发包 => 包永远发不出去（连接没了），
     那不叫优雅离服，那叫「多发了一个没人收到的包」。

  C. ZIGZAG —— Disconnect::Serializ() 里 reason 字段必须用 **WriteVarInt**（zigzag32），
     与入站 Deserializ() 的 ZigZagDecode32 成对。写成 WriteVarUInt 的话：
     客户端发 reason=1 出去会变成字节 0x01（服务端解成 -1），
     而正确写法应发 0x02 —— 属静默改变线格式（不报错、服务端另有解读）。

  D. WIRING —— 方法表条目与实现函数都必须存在（防「注册了但没实现」= 开注册即
     LNK2001 / 或在 C-API 里直接挂 NULL 崩）。

用法：
    python tools/_audit_quit.py              # 扫真实源码
    python tools/_audit_quit.py --selftest   # 阳性对照（检查器本身是否有效）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

# ---- 不变量 A 的扫描面：三个 Python 入口 ----------------------------------
# (相对路径, 入口标识符, 期望出现 quitGame 的调用形状)
# ⚠ PythonToolsWrapper.cpp 用的是 pybind11 **lambda** 风格（m.def("name", [](...){...})），
#   没有函数名可供 find_function 抽取 —— 那里改用 `m.def` 条目抽取（见 extract_entry_body）。
ENTRY_TARGETS = [
    ("Python/PythonToolsWrapper.cpp", "quit_game",    r"quitGame\s*\("),
    ("Python/py_prism_game.cpp",      "prism_quit",   r"quitGame\s*\("),
    ("Python/engine.cpp",             "quit_process", r"quitGame\s*\("),
]

# pybind11 入口：m.def("name", <lambda|fn>) —— 用于把 lambda 体当作入口体
RE_PYBIND_DEF = re.compile(r'm\.def\(\s*"([A-Za-z_]\w*)"')

# ---- 不变量 B/C/D 的扫描面 ----------------------------------------------
IMPL_FILE = "Core/ClientInstance.cpp"
IMPL_FUNC = "quitGame"
PKT_CPP = "Packets/Disconnect.cpp"
PKT_H = "Packets/Disconnect.h"
PKT_FUNCS = ["ID", "Deserializ", "Serializ"]

# C 扩展方法表（含实现函数名的表：条目 -> 该条目引用的实现函数必须存在）
METHOD_TABLES = [
    # (相对路径, 表名, 条目名, 实现函数名的正则捕获组)
    ("Python/engine.cpp",            "EngineMethods",      r'\{\s*"quit"\s*,\s*([A-Za-z_]\w*)\s*,'),
    ("Python/py_prism_game.cpp",     "prism_methods",      r'\{\s*"quit"\s*,\s*([A-Za-z_]\w*)\s*,'),
]
# pybind11 入口（m.def 形式）：条目名 -> 值必须是 lambda 或函数指针
PYBIND_ENTRY_RE = re.compile(r'm\.def\(\s*"([A-Za-z_]\w*)"')

# 三段式的三个动作（顺序敏感）
RE_ACT_SEND = re.compile(r"\bWritePacket\s*\(|\.Serializ\s*\(\s*\)")
RE_ACT_FLUSH = re.compile(r"\bhasPendingSendData\s*\(|\bsleep_for\s*\(|\byield\s*\(")
RE_ACT_TEARDOWN = re.compile(r"\bdisconnect\s*\(\s*\)")

# 不能出现在 quitGame 体里的「就地拆线」旁证：直接写 Disconnect 包 + 立刻 disconnect
RE_DISCONNECT_CTOR = re.compile(r"\bDisconnect\s+\w*\s*\{|\bDisconnect\s+\w+\s*;")

# zigzag 判据（不变量 C）
RE_REASON_WRITE = re.compile(r"\bWriteVar(?:Int|UInt)\w*\s*\(\s*(?:reason|this->reason|d\.reason)\b")
ZIGZAG_WRITER = "WriteVarInt"
LEB_WRITER = "WriteVarUInt"

# 地板值：扫真实文件时至少要看到这么多命中，否则判定「检查器根本没看进东西」
FLOOR_ENTRIES = 3        # 三个入口全在
FLOOR_ACTIONS = 3        # 三段式动作全在


def strip_line_comments(src):
    """逐行去掉 // 之后的内容。行号保持不变。

    ⚠ 必须做：本工程大量**承重注释**里就写着 `conn->WritePacket(d)` /
      `disconnect();` 这类示例代码，不去注释会把注释本身报成缺陷（假阳性）。
    """
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return out


def read(rel):
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8", errors="replace").read()
    except OSError:
        return None


# ---------------------------------------------------------------------------
# 函数体抽取：本工程两种形状
#   C 风格        void ClientInstance::quitGame(...) { ... }   -> 靠花括号配平
#   C-API/pybind  static PyObject* prism_quit(...) { ... }      -> 同上
# 为简单可靠，统一用「从签名行起花括号配平到 0」的办法。
# ---------------------------------------------------------------------------
RE_SIGNATURE = re.compile(r"^\s*[\w:<>\*&\s]*?\b([A-Za-z_]\w*)\s*\([^;{]*\)\s*(\{)?\s*$")


def iter_functions(lines):
    """-> [(name, start, end_exclusive)]，start 是签名行。"""
    out = []
    i = 0
    n = len(lines)
    while i < n:
        m = RE_SIGNATURE.match(lines[i])
        if not m:
            i += 1
            continue
        name = m.group(1)
        # 找函数体的第一个 '{'
        j = i
        depth = 0
        opened = False
        while j < n:
            for ch in lines[j]:
                if ch == "{":
                    depth += 1
                    opened = True
                elif ch == "}":
                    depth -= 1
            if opened and depth <= 0:
                break
            j += 1
        if opened:
            out.append((name, i, min(j + 1, n)))
            i = j + 1
        else:
            i += 1
    return out


def find_function(name, lines):
    """按名字找函数体 (start, end) —— 取**最后一次**定义（覆盖前向声明）"""
    hits = [sp for fn, s, e in iter_functions(lines) if fn == name for sp in [(s, e)]]
    return hits[-1] if hits else None


def find_pybind_entry(name, lines):
    """找 `m.def("name", ...)` 条目体 (start, end)。

    pybind11 的 lambda 风格没有函数名，只能从 m.def 条目往后按花括号/圆括号配平取体。
    返回 None = 该条目不存在。
    """
    pat = re.compile(r'm\.def\(\s*"' + re.escape(name) + r'"')
    for i, line in enumerate(lines):
        if not pat.search(line):
            continue
        # 从条目行起做括号配平：m.def( ... ) 的圆括号收完即条目结束
        depth_p = 0
        j = i
        started = False
        while j < len(lines):
            for ch in lines[j]:
                if ch == "(":
                    depth_p += 1
                    started = True
                elif ch == ")":
                    depth_p -= 1
            if started and depth_p <= 0:
                return (i, j + 1)
            j += 1
        return (i, len(lines))
    return None


# ---------------------------------------------------------------------------
# 不变量 A：三个入口都必须落在 quitGame() 上
# ---------------------------------------------------------------------------
def check_entries(sources):
    findings = []
    n_ok = 0
    for rel, fnname, want in ENTRY_TARGETS:
        src = sources.get(rel)
        if src is None:
            findings.append(("FAIL", rel, 0, "入口文件缺失：%s" % rel))
            continue
        lines = strip_line_comments(src)
        # 优先按函数名找；找不到再按 pybind11 `m.def("name", ...)` 条目找（lambda 风格）。
        span = find_function(fnname, lines)
        style = "函数体"
        if span is None:
            span = find_pybind_entry(fnname, lines)
            style = "m.def 条目（lambda）"
        if span is None:
            findings.append(("FAIL", rel, 0,
                             "入口不存在：%s —— 既不是同名函数、也没有对应的 m.def 条目"
                             % fnname))
            continue
        s, e = span
        body = "\n".join(lines[s:e])
        if re.search(want, body):
            n_ok += 1
            findings.append(("OK", rel, s + 1,
                             "%s（%s）落在唯一的 ClientInstance::quitGame() 上" % (fnname, style)))
        else:
            findings.append(("FAIL", rel, s + 1,
                             "%s（%s）**没有**调用 ClientInstance::quitGame() —— "
                             "若它自己拼 WritePacket(Disconnect)+disconnect()，两处实现会漂移；"
                             "若它调的是 disconnect()，那是「就地拆线」不是优雅离服" % (fnname, style)))
        # 追加：入口体里不得直接构造 Disconnect 包（线格式细节只许留一处）
        if re.search(RE_DISCONNECT_CTOR, body):
            findings.append(("FAIL", rel, s + 1,
                             "%s() 体里直接构造了 Disconnect 包 —— 线格式细节必须只留在 "
                             "ClientInstance::quitGame()/Packets/Disconnect.cpp 一处" % fnname))
    return findings, n_ok


# ---------------------------------------------------------------------------
# 不变量 B：三段式顺序
# ---------------------------------------------------------------------------
def check_order(src):
    findings = []
    if src is None:
        return [("FAIL", IMPL_FILE, 0, "实现文件缺失：%s" % IMPL_FILE)], 0
    lines = strip_line_comments(src)
    span = find_function(IMPL_FUNC, lines)
    if span is None:
        return [("FAIL", IMPL_FILE, 0,
                 "ClientInstance::%s() 不存在 —— 三个 Python 入口都指向它" % IMPL_FUNC)], 0
    s, e = span
    pos_send = pos_flush = pos_teardown = None
    for i in range(s, e):
        if pos_send is None and RE_ACT_SEND.search(lines[i]):
            pos_send = i
        if pos_flush is None and RE_ACT_FLUSH.search(lines[i]):
            pos_flush = i
        # 拆线：找**最后**一次 disconnect()（flush 之后的那次；前面的早退分支不算）
        if RE_ACT_TEARDOWN.search(lines[i]):
            pos_teardown = i

    n_act = 0
    for name, p in (("① 发离服包", pos_send), ("② 等 flush", pos_flush), ("③ 拆连接", pos_teardown)):
        if p is None:
            findings.append(("FAIL", IMPL_FILE, s + 1,
                             "quitGame() 缺少三段式的 %s —— 优雅离服必须三段齐全" % name))
        else:
            n_act += 1

    if pos_send is not None and pos_flush is not None and pos_send >= pos_flush:
        findings.append(("FAIL", IMPL_FILE, s + 1,
                         "顺序错：等 flush 出现在发离服包**之前**（行 %d >= %d）"
                         % (pos_flush + 1, pos_send + 1)))
    if pos_flush is not None and pos_teardown is not None and pos_flush >= pos_teardown:
        findings.append(("FAIL", IMPL_FILE, s + 1,
                         "顺序错：拆连接出现在等 flush **之前**（行 %d >= %d）—— "
                         "先拆线的话离服包永远发不出去，退回成「就地拆线」"
                         % (pos_teardown + 1, pos_flush + 1)))
    if pos_send is not None and pos_teardown is not None and pos_send >= pos_teardown:
        findings.append(("FAIL", IMPL_FILE, s + 1,
                         "顺序错：拆连接出现在发离服包**之前**（行 %d >= %d）"
                         % (pos_teardown + 1, pos_send + 1)))

    if n_act == 3 and not any(f[0] == "FAIL" for f in findings):
        findings.append(("OK", IMPL_FILE, s + 1,
                         "三段式齐全且顺序正确（发 %d -> flush %d -> 拆线 %d）"
                         % (pos_send + 1, pos_flush + 1, pos_teardown + 1)))
    return findings, n_act


# ---------------------------------------------------------------------------
# 不变量 C：reason 必须是 zigzag（WriteVarInt）
# ---------------------------------------------------------------------------
def check_zigzag(src):
    findings = []
    if src is None:
        return [("FAIL", PKT_CPP, 0, "文件缺失：%s" % PKT_CPP)], 0
    lines = strip_line_comments(src)
    span = find_function("Serializ", lines)
    if span is None:
        return [("FAIL", PKT_CPP, 0,
                 "Disconnect::Serializ() 不存在 —— 出站方向无法序列化，quitGame() 发不出包")], 0
    s, e = span
    hits = 0
    for i in range(s, e):
        m = RE_REASON_WRITE.search(lines[i])
        if not m:
            continue
        hits += 1
        txt = lines[i]
        if ZIGZAG_WRITER in txt:
            findings.append(("OK", PKT_CPP, i + 1,
                             "reason 用 %s（zigzag32），与入站 ZigZagDecode32 成对" % ZIGZAG_WRITER))
        elif LEB_WRITER in txt:
            findings.append(("FAIL", PKT_CPP, i + 1,
                             "reason 用了 %s（纯 LEB128）—— 与入站 ZigZagDecode32 **不互逆**："
                             "发 1 出去落成 0x01，服务端解成 -1；正确应发 0x02。"
                             "详见协议 JSON 的 packet_disconnect.reason = DisconnectFailReason(zigzag32)"
                             % LEB_WRITER))
        else:
            findings.append(("FAIL", PKT_CPP, i + 1,
                             "reason 的写入函数既不是 zigzag 也不是 LEB128，无法判定线格式"))
    if hits == 0:
        findings.append(("FAIL", PKT_CPP, s + 1,
                         "Serializ() 里没有写 reason —— 漏字段会整帧错位"))
    return findings, hits


# ---------------------------------------------------------------------------
# 不变量 D：方法表条目 <-> 实现函数（防「注册了但没实现」）
# ---------------------------------------------------------------------------
def check_wiring(sources):
    findings = []
    for rel, table, entry_re in METHOD_TABLES:
        src = sources.get(rel)
        if src is None:
            findings.append(("FAIL", rel, 0, "文件缺失：%s" % rel))
            continue
        lines = strip_line_comments(src)
        defined = set(fn for fn, _s, _e in iter_functions(lines))
        m = re.search(entry_re, src)
        if not m:
            findings.append(("FAIL", rel, 0,
                             "%s 方法表里没有 \"quit\" 条目" % table))
            continue
        impl = m.group(1)
        if impl in defined:
            findings.append(("OK", rel, 0,
                             "%s 的 \"quit\" -> %s()，实现存在" % (table, impl)))
        else:
            findings.append(("FAIL", rel, 0,
                             "%s 的 \"quit\" 指向 %s()，但该函数没有定义 "
                             "—— 开注册即 LNK2001（cl /Zs 查不出）" % (table, impl)))

    # pybind11 入口：tools.quit_game / tools.quit_status 必须在 m.def 表里
    wsrc = sources.get("Python/PythonToolsWrapper.cpp")
    if wsrc is not None:
        names = set(PYBIND_ENTRY_RE.findall(wsrc))
        for want in ("quit_game", "quit_status"):
            if want in names:
                findings.append(("OK", "Python/PythonToolsWrapper.cpp", 0,
                                 "tools.%s 已注册" % want))
            else:
                findings.append(("FAIL", "Python/PythonToolsWrapper.cpp", 0,
                                 "tools.%s 没有注册（m.def 里找不到）" % want))
    return findings


# ---------------------------------------------------------------------------
# 地板值：证明检查器真的看进了东西
# ---------------------------------------------------------------------------
def floors(sources):
    n_entries = n_actions = 0
    for rel, fnname, _ in ENTRY_TARGETS:
        src = sources.get(rel)
        if src is None:
            continue
        lines = strip_line_comments(src)
        if find_function(fnname, lines) is not None or find_pybind_entry(fnname, lines) is not None:
            n_entries += 1
    src = sources.get(IMPL_FILE)
    if src is not None:
        lines = strip_line_comments(src)
        span = find_function(IMPL_FUNC, lines)
        if span:
            body = lines[span[0]:span[1]]
            for rex in (RE_ACT_SEND, RE_ACT_FLUSH, RE_ACT_TEARDOWN):
                if any(rex.search(l) for l in body):
                    n_actions += 1
    return n_entries, n_actions


# ---------------------------------------------------------------------------
# 报告
# ---------------------------------------------------------------------------
def report(findings, n_ent, n_act, n_zig):
    fails = [f for f in findings if f[0] == "FAIL"]
    print("离服入口 = %d/%d 个 | 三段式动作 = %d/3 个 | reason 写入点 = %d 处 | FAIL = %d 处"
          % (n_ent, FLOOR_ENTRIES, n_act, n_zig, len(fails)))
    if n_ent < FLOOR_ENTRIES or n_act < FLOOR_ACTIONS:
        print("!! 自检失败：命中数低于地板值（入口>=%d, 动作>=%d）—— 检查器可能没看进东西"
              % (FLOOR_ENTRIES, FLOOR_ACTIONS))
        fails = fails + [("FAIL", "(floor)", 0, "命中数低于地板值")]
    for level, rel, ln, msg in sorted(findings, key=lambda x: (x[1], x[2])):
        where = ("%s:%d" % (rel, ln)) if ln else rel
        print("  %-4s %s  %s" % (level, where, msg))
    return 1 if fails else 0


# ---------------------------------------------------------------------------
# 阳性/阴性对照
# ---------------------------------------------------------------------------
# 1) 正确形状：三段齐全、顺序对、落在 quitGame 上
SHAPE_ENTRY_OK = """\
static PyObject* quit_process(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci) Py_RETURN_FALSE;
    if (ci->quitGame("", 500)) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}
"""
# 2) 缺陷形状：入口自己手搓「就地拆线」
SHAPE_ENTRY_BAD = """\
static PyObject* quit_process(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci) Py_RETURN_FALSE;
    Disconnect d{};
    ci->getInstanceShared()->WritePacket(d);
    ci->disconnect();
    Py_RETURN_FALSE;
}
"""
# 3) 注释里的假命中：必须剥掉
SHAPE_ENTRY_COMMENT = """\
static PyObject* quit_process(PyObject* self, PyObject* args) {
    // 反例：ci->getInstanceShared()->WritePacket(d); 然后 ci->disconnect();
    if (g_client_instance) g_client_instance->quitGame("", 500);
    Py_RETURN_FALSE;
}
"""

# 3b) pybind11 lambda 风格入口（PythonToolsWrapper.cpp 的实际形状）
SHAPE_ENTRY_LAMBDA_OK = """\
PYBIND11_MODULE(tools, m) {
    m.def("quit_game",
          [](const std::string& message, int flushTimeoutMs) -> bool {
              ClientInstance* ci = g_client_instance;
              if (!ci) return false;
              return ci->quitGame(message, flushTimeoutMs);
          },
          py::arg("message") = "",
          "优雅离服。");
}
"""
# 3c) pybind11 lambda 风格但自己手搓拆线 —— 必须 FAIL
SHAPE_ENTRY_LAMBDA_BAD = """\
PYBIND11_MODULE(tools, m) {
    m.def("quit_game",
          [](const std::string& message) -> bool {
              Disconnect d{};
              g_client_instance->getInstanceShared()->WritePacket(d.Serializ());
              g_client_instance->disconnect();
              return true;
          },
          "优雅离服。");
}
"""

# 4) 正确形状：三段顺序
SHAPE_IMPL_OK = """\
bool ClientInstance::quitGame(const std::string& message, int flushTimeoutMs) {
    Disconnect d{};
    const std::vector<unsigned char> frame = d.Serializ();
    conn->WritePacket(frame);
    while (conn->hasPendingSendData()) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    disconnect();
    return true;
}
"""
# 5) 缺陷形状：先拆线再发包
SHAPE_IMPL_TEARDOWN_FIRST = """\
bool ClientInstance::quitGame(const std::string& message, int flushTimeoutMs) {
    disconnect();
    Disconnect d{};
    conn->WritePacket(d.Serializ());
    return true;
}
"""
# 6) 缺陷形状：缺 flush
SHAPE_IMPL_NO_FLUSH = """\
bool ClientInstance::quitGame(const std::string& message, int flushTimeoutMs) {
    Disconnect d{};
    conn->WritePacket(d.Serializ());
    disconnect();
    return true;
}
"""
# 7) 缺陷形状：缺发包
SHAPE_IMPL_NO_SEND = """\
bool ClientInstance::quitGame(const std::string& message, int flushTimeoutMs) {
    while (conn->hasPendingSendData()) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    disconnect();
    return true;
}
"""

# 8) 正确形状：reason 走 zigzag
SHAPE_ZIGZAG_OK = """\
std::vector<unsigned char> Disconnect::Serializ() {
    BinaryWriter bw(8);
    bw.WriteVarUInt32(ID());
    bw.WriteVarInt(reason);
    return bw.vect();
}
"""
# 9) 缺陷形状：reason 走 LEB128（WriteVarUInt）
SHAPE_ZIGZAG_BAD = """\
std::vector<unsigned char> Disconnect::Serializ() {
    BinaryWriter bw(8);
    bw.WriteVarUInt32(ID());
    bw.WriteVarUInt(reason);
    return bw.vect();
}
"""
# 10) 缺陷形状：漏写 reason
SHAPE_ZIGZAG_MISSING = """\
std::vector<unsigned char> Disconnect::Serializ() {
    BinaryWriter bw(8);
    bw.WriteVarUInt32(ID());
    return bw.vect();
}
"""

# 11) 缺陷形状：方法表指向不存在的实现
SHAPE_WIRING_BAD = """\
static PyMethodDef EngineMethods[] = {
    {"quit", quit_process, METH_VARARGS, "quit"},
    {NULL, NULL, 0, NULL}
};
static PyObject* something_else(PyObject* self, PyObject* args) { Py_RETURN_NONE; }
"""


def selftest():
    bad = 0
    total = 0

    def run_entry(src, want_fail):
        nonlocal bad, total
        total += 1
        # 片段只覆盖一个文件，另外两个入口文件用空壳占位：本样例只断言「该文件的
        # 命中结果」，不把「别的文件缺失」计入（那是真实扫描才该报的）。
        f, _n = check_entries({"Python/engine.cpp": src})
        n_fail = len([x for x in f if x[0] == "FAIL" and "文件缺失" not in x[3]])
        ok = (n_fail == want_fail)
        print("  %s  %-50s FAIL=%d(want %d)"
              % ("PASS" if ok else "FAIL", "入口形状", n_fail, want_fail))
        if not ok:
            bad += 1
            for level, rel, ln, msg in f:
                if level == "FAIL":
                    print("        -> " + msg)

    def run_lambda(src, want_fail):
        nonlocal bad, total
        total += 1
        # pybind11 风格：走 find_pybind_entry，文件键用 PythonToolsWrapper.cpp
        f, _n = check_entries({"Python/PythonToolsWrapper.cpp": src})
        n_fail = len([x for x in f if x[0] == "FAIL" and "文件缺失" not in x[3]])
        ok = (n_fail == want_fail)
        print("  %s  %-50s FAIL=%d(want %d)"
              % ("PASS" if ok else "FAIL", "入口形状(pybind lambda)", n_fail, want_fail))
        if not ok:
            bad += 1
            for level, rel, ln, msg in f:
                if level == "FAIL":
                    print("        -> " + msg)

    def run_impl(src, want_fail):
        nonlocal bad, total
        total += 1
        f, _n = check_order(src)
        n_fail = len([x for x in f if x[0] == "FAIL"])
        ok = (n_fail == want_fail)
        print("  %s  %-50s FAIL=%d(want %d)"
              % ("PASS" if ok else "FAIL", "三段式形状", n_fail, want_fail))
        if not ok:
            bad += 1
            for level, rel, ln, msg in f:
                if level == "FAIL":
                    print("        -> " + msg)

    def run_zig(src, want_fail):
        nonlocal bad, total
        total += 1
        f, _n = check_zigzag(src)
        n_fail = len([x for x in f if x[0] == "FAIL"])
        ok = (n_fail == want_fail)
        print("  %s  %-50s FAIL=%d(want %d)"
              % ("PASS" if ok else "FAIL", "zigzag 形状", n_fail, want_fail))
        if not ok:
            bad += 1
            for level, rel, ln, msg in f:
                if level == "FAIL":
                    print("        -> " + msg)

    print("-- 不变量 A：入口必须落在 quitGame() 上 --")
    run_entry(SHAPE_ENTRY_OK, 0)
    run_entry(SHAPE_ENTRY_BAD, 2)      # 没调 quitGame + 自己构造 Disconnect
    run_entry(SHAPE_ENTRY_COMMENT, 0)  # 注释里的假命中必须剥掉
    # pybind11 lambda 风格：条目标识符与 m.def 条目名同名，靠 find_pybind_entry 抽体
    run_lambda(SHAPE_ENTRY_LAMBDA_OK, 0)
    run_lambda(SHAPE_ENTRY_LAMBDA_BAD, 2)

    print("-- 不变量 B：三段式顺序 --")
    run_impl(SHAPE_IMPL_OK, 0)
    # 先拆线再发包：缺 flush(1) + 拆线早于发包(1) = 2
    run_impl(SHAPE_IMPL_TEARDOWN_FIRST, 2)
    # 缺 flush：只报「缺 ② 等 flush」1 条（发包与拆线的相对顺序是对的）
    run_impl(SHAPE_IMPL_NO_FLUSH, 1)
    # 缺发包：报「缺 ① 发离服包」1 条
    run_impl(SHAPE_IMPL_NO_SEND, 1)

    print("-- 不变量 C：reason 必须是 zigzag --")
    run_zig(SHAPE_ZIGZAG_OK, 0)
    run_zig(SHAPE_ZIGZAG_BAD, 1)
    run_zig(SHAPE_ZIGZAG_MISSING, 1)

    print("-- 不变量 D：方法表 <-> 实现 --")
    total += 1
    f = check_wiring({"Python/engine.cpp": SHAPE_WIRING_BAD})
    n_fail = len([x for x in f if x[0] == "FAIL"])
    ok = (n_fail >= 1)   # 指向 quit_process 但没定义 -> 必须 FAIL
    print("  %s  %-50s FAIL=%d(want >=1)" % ("PASS" if ok else "FAIL", "方法表指向缺失实现", n_fail))
    if not ok:
        bad += 1

    print("-- 地板值：能拦住「什么都没扫到」 --")
    total += 1
    n_ent, n_act = floors({})
    hit = (n_ent < FLOOR_ENTRIES or n_act < FLOOR_ACTIONS)
    print("  %s  %-50s ent=%d act=%d -> 地板命中=%s"
          % ("PASS" if hit else "FAIL", "空源必须被地板拦住", n_ent, n_act, hit))
    if not hit:
        bad += 1

    print("自检：%d/%d 通过" % (total - bad, total))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()

    watch = [rel for rel, _f, _r in ENTRY_TARGETS]
    watch += [IMPL_FILE, PKT_CPP]
    sources = {}
    for rel in watch:
        txt = read(rel)
        if txt is not None:
            sources[rel] = txt

    findings = []
    ent_f, n_ent = check_entries(sources)
    order_f, n_act = check_order(sources.get(IMPL_FILE))
    zig_f, n_zig = check_zigzag(sources.get(PKT_CPP))
    wire_f = check_wiring(sources)
    findings = ent_f + order_f + zig_f + wire_f
    _e, _a = floors(sources)
    return report(findings, n_ent, n_act, n_zig)


if __name__ == "__main__":
    sys.exit(main())
