# -*- coding: utf-8 -*-
"""加载屏（ServerboundLoadingScreen / id=312）发包点审计。

为什么需要这个检查器
------------------
加载屏在协议里是一个**状态机**：服务端开一次加载屏 -> 客户端 start -> ... -> 客户端 end。
凡是「没有 start 的 end」，服务端一律按 unexpected_packet 处理，直接断线。

实服已经踩过两次，两次都是 Disconnect reason=49 (unexpected_packet)：

  ① ClientInstance::respawn() 里硬编码发了一个 ``{ 0xb8,0x02,0x04,0x00 }``
     （= ServerboundLoadingScreen{end, 无 id}），凭空结束一个服务端没开过的屏。
  ② onChangeDimension 对**没带 loading_screen_id** 的 ChangeDimension 也回了 start/end。
     判据（protocol/io.go:OptionalFunc 已核对：option 段 = 1 字节 bool 前缀 + 值）：
     服务端不带 ID ⇒ 它没开屏 ⇒ 客户端无屏可汇报，只该回 PlayerAction{dimension_change_ack}。
     同维度死亡不走本包，所以一直正常；「传送到其它维度后死亡」才踩响。

因此本检查器把两件事钉死：
  A. 「哪个函数允许发 start / 哪个允许发 end」= 白名单，任何新增或错配都会 FAIL。
     三条路径就是全部（与 FFM 的三处一一对应）：

        路径                         start                     end
        进服                        onItemRegistry            tryFinaliseSpawn
                                    (conn.go:1286)            (conn.go:1406)
        维度切换（成对，同一函数）  onChangeDimension         onChangeDimension
                                    (packet_handler.go:18)    (packet_handler.go:26)

  B. 维度切换那条路径的每个构造点**必须**处在 ``if (... HasLoadingScreenID ...)`` 的块内 ——
     即「只在服务端确实开过屏时才回屏状态」。少了这个守卫 = 会重现缺陷 ②。

另外禁止任何形式的「裸字节数组帧」（直接写出包 ID 312 的字节），
因为裸帧绕过了 PacketBase，改包 ID / 改字段时不会被任何别的东西发现。

⚠ 裸帧判据是纯字节对匹配（'0xb8, 0x02'），因此必须排除大块常量表：
   加密载荷、内嵌 zip/图片字节里任意两个相邻字节都可能恰好是包 ID 312，
   它们是**数据**不是发包点。实况误报：application/Python/python_compat_bundle.cpp:2868
   （kPythonCompatZip[] 载荷第 2861 个字节，上下文 2849-2875 全是 hex）。
   处置：连续 PURE_HEX_BLOCK_MIN(=8) 行以上的「整行纯 0xNN + 逗号/空白」行块整块跳过
   （见 constant_table_mask）。门槛取 8 是为了不吞掉「手写多行裸帧」——那种写法只有几行。

用法：
    python tools/_audit_loading_screen.py             # 扫真实源码树
    python tools/_audit_loading_screen.py --selftest  # 阳性对照（检查器本身是否有效）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

# 允许发加载屏包的位置：文件相对路径 -> {函数名: 允许的 type 集合}
WHITELIST = {
    "Core/CallbackManager.cpp": {
        "onItemRegistry":    {"start"},
        "tryFinaliseSpawn":  {"end"},
        "onChangeDimension": {"start", "end"},
    },
}
# 包类自身的定义文件不算发包点
DEF_FILES = {"Packets/ServerboundLoadingScreen.h", "Packets/ServerboundLoadingScreen.cpp"}

# 「必须带守卫」的发包点：这些位置的每个构造点都得落在 if(...HasLoadingScreenID...) 块内。
# 依据见模块 docstring 的缺陷 ②：服务端没开屏时回屏状态 = unexpected_packet。
GUARDED_SITES = {("Core/CallbackManager.cpp", "onChangeDimension")}
# 守卫条件里的判据名（ChangeDimension 包里「服务端开过屏」的唯一判据）
GUARD_TOKEN = "HasLoadingScreenID"
RE_GUARD = re.compile(r"\bif\s*\([^)]*" + GUARD_TOKEN)
# 从构造点往上回溯多少行找守卫（要够跨过 endScreen 到 if 的距离）
GUARD_LOOKBACK = 20

# 构造式：`ServerboundLoadingScreen xxx;` / `ServerboundLoadingScreen xxx{...}`
# 不匹配 `class ServerboundLoadingScreen :`、`#include`、`ServerboundLoadingScreen::`
RE_CTOR = re.compile(r"\bServerboundLoadingScreen\s+([A-Za-z_]\w*)\s*[;{]", re.M)
# 构造点之后若干行内必须出现显式 Type 赋值
RE_TYPE = re.compile(r"LoadingScreenType(Start|End|Unknown)")
TYPE_WINDOW = 5
# 裸帧：直接写出包 ID 312 = 0xB8 0x02
RE_RAW_FRAME = re.compile(r"0x[bB]8\s*,\s*0x02")
# 「纯 hex 字节行」：整行只由 0xNN 加逗号/空白组成（嵌入载荷、图片字节、密钥常量表的形态）
RE_PURE_HEX_LINE = re.compile(r"^0[xX][0-9a-fA-F]{1,2}(\s*,\s*0[xX][0-9a-fA-F]{1,2})*,?$")
# 连续多少行纯 hex 才算「常量表数据块」。
# 取 8：内嵌载荷/图片字节动辄成百上千行（实况：python_compat_bundle.cpp 里那段 5854 行），
# 而手写的裸帧/构造点按每行 4~8 字节排也只有几行 —— 门槛卡在 8 既不误伤大表，
# 又保留了抓「手写多行裸帧」的能力（低于门槛的纯 hex 段仍按代码处理）。
PURE_HEX_BLOCK_MIN = 8
# 函数名：回溯最近的 `Ret Class::Func(` 或 `Ret Func(`
RE_FUNC = re.compile(r"^\s*[\w:<>\*&\s]*?([A-Za-z_]\w*)\s*::\s*([A-Za-z_]\w*)\s*\(")
RE_FUNC_PLAIN = re.compile(r"^\s*[A-Za-z_][\w:<>\*&\s]*?\s([A-Za-z_]\w*)\s*\(")
# 行注释（行内 // 之后），用于跳过注释里的示例代码
RE_LINE_COMMENT = re.compile(r"//.*$")


def strip_line_comments(src):
    """逐行去掉 // 之后的内容。行号保持不变（用等长的空行占位）。

    ⚠ 必须做：承重注释里就写着 ``{ 0xb8,0x02,0x04,0x00 }`` 这个反例，
      不去注释会把注释本身报成缺陷（假阳性）。
    """
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return out


def constant_table_mask(lines):
    """标记「大块常量表数据行」：连续 PURE_HEX_BLOCK_MIN 行及以上的纯 hex 行块。

    为什么必须跳过
    --------------
    裸帧判据 RE_RAW_FRAME 是**纯字节对匹配**（'0xb8, 0x02'），本身不带任何语句上下文要求。
    一旦落到大块常量表中间就会误报：加密载荷、内嵌 zip/图片字节里任意两个相邻字节都可能
    恰好是 0xB8 0x02（正是包 ID 312 的字节值），但它们只是数据，不是「构造并发了一个加载屏包」。
    实况：application/Python/python_compat_bundle.cpp:2868 那行
    '0x12, 0xd9, 0xe9, 0xb8, 0x02, 0xc7, ...' 是 kPythonCompatZip[] 载荷里的字节，
    上下文 2849-2875 全是 hex —— 0xb8 0x02 只是碰巧相邻，不是发包点。

    判据取向：按「整行形状」判，比要求同行含 '{' 或 '=' 更稳 ——
    常量表的第一行才带 '= {'、最后一行带 '};'，中间几千行什么都没有。

    返回 bool 列表（与 lines 等长），True = 该行属于常量表数据块，应整体跳过。
    """
    n = len(lines)
    pure = [bool(RE_PURE_HEX_LINE.match(l.strip())) for l in lines]
    mask = [False] * n
    i = 0
    while i < n:
        if not pure[i]:
            i += 1
            continue
        j = i
        while j < n and pure[j]:
            j += 1
        if j - i >= PURE_HEX_BLOCK_MIN:
            for k in range(i, j):
                mask[k] = True
        i = j
    return mask


def enclosing_func(lines, idx):
    """从 idx 行往上找最近的函数定义头，返回函数名（找不到给 '?'）。"""
    for j in range(idx, max(-1, idx - 400), -1):
        m = RE_FUNC.match(lines[j])
        if m:
            return m.group(2)
        m = RE_FUNC_PLAIN.match(lines[j])
        if m:
            name = m.group(1)
            if name not in ("if", "for", "while", "switch", "return", "else", "catch"):
                return name
    return "?"


def has_guard_above(lines, idx):
    """从 idx 行往上回溯，判断该构造点是否被 ``if (... HasLoadingScreenID ...)`` 包住。

    回溯在「遇到本层的 ``}``」处停止 —— 那说明已经走出守卫块了。
    只判「最近的守卫」，不要求守卫就在紧邻上一行（endScreen 与 if 之间隔着 ack 的写入）。
    """
    for j in range(idx - 1, max(-1, idx - 1 - GUARD_LOOKBACK), -1):
        if RE_GUARD.search(lines[j]):
            return True
        if lines[j].strip() == "}":
            return False
    return False


def check_sources(sources):
    """sources: {相对路径: 源码文本} -> findings: [(level, rel, line_no, msg)]"""
    findings = []
    for rel, src in sorted(sources.items()):
        # 先剥行注释，再算常量表掩码：注释里写着反例字节的样本不能被当成 hex 行
        lines = strip_line_comments(src)
        relk = rel.replace("\\", "/")
        allowed_map = WHITELIST.get(relk)
        const_table = constant_table_mask(lines)

        for i, line in enumerate(lines):
            # 大块常量表里的字节只是数据（载荷/图片/密钥），不是构造点，整块跳过。
            # 不跳过的话，纯字节对判据会误中载荷里任意相邻的 0xB8 0x02。
            if const_table[i]:
                continue
            if RE_RAW_FRAME.search(line):
                findings.append(("FAIL", rel, i + 1,
                                 "裸字节数组帧（包 ID 312 直接写字面量）——"
                                 "绕过 PacketBase，改包 ID/字段时不会被发现：" + line.strip()))
            for m in RE_CTOR.finditer(line):
                if relk in DEF_FILES:
                    continue
                fn = enclosing_func(lines, i)
                # 从构造行起向后找显式 Type 赋值（约定：构造后紧邻赋值）
                kind = None
                for j in range(i, min(len(lines), i + TYPE_WINDOW)):
                    t = RE_TYPE.search(lines[j])
                    if t:
                        kind = t.group(1).lower()
                        break
                if kind is None:
                    findings.append(("FAIL", rel, i + 1,
                                     "无法判定 start/end：" + fn + "() 里的 " + m.group(1) +
                                     " 之后 " + str(TYPE_WINDOW) + " 行内没有 LoadingScreenType* 赋值"))
                    continue
                allowed = allowed_map.get(fn) if allowed_map else None
                if allowed and kind in allowed:
                    findings.append(("OK", rel, i + 1,
                                     "白名单内发包点 " + fn + "() 发 " + kind))
                elif allowed:
                    findings.append(("FAIL", rel, i + 1,
                                     "类型错配：" + fn + "() 只允许发 " + "/".join(sorted(allowed)) +
                                     "，这里却在发 " + kind + "（加载屏会被发成不成对的状态机）"))
                else:
                    findings.append(("FAIL", rel, i + 1,
                                     "白名单外构造加载屏包：函数 " + fn + "() 里的 " + m.group(1) +
                                     " 发 " + kind + "。没有 start 的 end 会被服务端判 unexpected_packet"))

                # 守卫检查：维度切换那条路径必须「只在服务端开过屏时才回屏状态」
                if (relk, fn) in GUARDED_SITES and not has_guard_above(lines, i):
                    findings.append(("FAIL", rel, i + 1,
                                     "维度切换的发屏点没有 " + GUARD_TOKEN + " 守卫：" + fn + "() 里的 " +
                                     m.group(1) + " 会对着「服务端没开屏」的 ChangeDimension 也回 "
                                     + kind + " -> unexpected_packet(49) 断线"))
    return findings


def collect_sources():
    out = {}
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames if d not in ("include", "obj", "Release", "Debug")]
        for fn in filenames:
            if not fn.endswith((".cpp", ".h", ".hpp", ".c")):
                continue
            p = os.path.join(dirpath, fn)
            rel = os.path.relpath(p, APP).replace("\\", "/")
            if rel.startswith("include/"):
                continue
            try:
                out[rel] = io.open(p, encoding="utf-8", errors="replace").read()
            except OSError:
                pass
    return out


def report(findings, n_files, n_ok_marker):
    fails = [f for f in findings if f[0] == "FAIL"]
    oks = [f for f in findings if f[0] == "OK"]
    print("扫描源文件 = %d 个 | 命中构造点 = %d 处 | 白名单内 = %d 处 | FAIL = %d 处"
          % (n_files, len(oks) + len(fails), len(oks), len(fails)))
    if n_ok_marker == 0:
        print("!! 自检失败：一个白名单内的构造点都没找到 —— 检查器可能根本没看进东西")
    for level, rel, ln, msg in sorted(findings):
        print("  %-4s %s:%d  %s" % (level, rel, ln, msg))
    return 1 if (fails or n_ok_marker == 0) else 0


SELFTEST_CLEAN = """\
#include "ServerboundLoadingScreen.h"
void CallbackManager::tryFinaliseSpawn(ConnectInstance* m_session) {
    ServerboundLoadingScreen endScreen;
    endScreen.Type = ServerboundLoadingScreen::LoadingScreenTypeEnd;
    m_session->WritePacket(endScreen);
}
"""

SELFTEST_BAD_RAW = """\
void ClientInstance::respawn() {
    // 原始缺陷：没 start 的 end
    std::vector<uint8_t> abcd = { 0xb8,0x02,0x04,0x00 };
    conn->WritePacket(abcd);
}
"""

SELFTEST_BAD_SITE = """\
void SomeOtherCallback::onSomething() {
    ServerboundLoadingScreen s;
    s.Type = ServerboundLoadingScreen::LoadingScreenTypeEnd;
}
"""

# 类型错配：onItemRegistry 是「进服发 start」的位置，发 end 也不允许
SELFTEST_BAD_KIND = """\
void CallbackManager::onItemRegistry(ConnectInstance* m_session, const std::vector<unsigned char>&) {
    ServerboundLoadingScreen s;
    s.Type = ServerboundLoadingScreen::LoadingScreenTypeEnd;
    m_session->WritePacket(s);
}
"""

# 缺陷 ② 的最小复现：维度切换里无条件回屏状态（实服配置就是这样）
SELFTEST_DIM_UNGUARDED = """\
void CallbackManager::onChangeDimension(ConnectInstance* m_session, const std::vector<unsigned char>&) {
    ServerboundLoadingScreen s;
    s.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
    m_session->WritePacket(s);
}
"""

# 修好之后的样子：两个构造点都在 HasLoadingScreenID 块内
SELFTEST_DIM_GUARDED = """\
void CallbackManager::onChangeDimension(ConnectInstance* m_session, const std::vector<unsigned char>&) {
    if (pkt.HasLoadingScreenID) {
        ServerboundLoadingScreen s;
        s.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
        m_session->WritePacket(s);

        ServerboundLoadingScreen e;
        e.Type = ServerboundLoadingScreen::LoadingScreenTypeEnd;
        m_session->WritePacket(e);
    }
}
"""

# 守卫块已经闭合才构造 -> 回溯必须在 } 处停下，判 FAIL
SELFTEST_DIM_GUARD_CLOSED = """\
void CallbackManager::onChangeDimension(ConnectInstance* m_session, const std::vector<unsigned char>&) {
    if (pkt.HasLoadingScreenID) {
        doSomething();
    }
    ServerboundLoadingScreen s;
    s.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
}
"""

# 守卫只写在注释里（承重注释误报的反例）-> 仍须 FAIL
SELFTEST_DIM_COMMENT_ONLY = """\
void CallbackManager::onChangeDimension(ConnectInstance* m_session, const std::vector<unsigned char>&) {
    // if (pkt.HasLoadingScreenID)
    ServerboundLoadingScreen s;
    s.Type = ServerboundLoadingScreen::LoadingScreenTypeStart;
}
"""


# 大块常量表（加密载荷/内嵌 zip）里碰巧出现 0xB8 0x02：纯字节对判据会误报，必须跳过。
# 实况来源：application/Python/python_compat_bundle.cpp:2868（kPythonCompatZip[] 载荷中间行）。
SELFTEST_HEX_TABLE = """\
extern const unsigned char kPayload[] = {
""" + "".join("    0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x,\n" % (
    (i * 37 + 11) & 0xFF, (i * 53 + 7) & 0xFF, 0xe9, (i * 91 + 3) & 0xFF,
    (i * 17 + 5) & 0xFF, (i * 29 + 13) & 0xFF, (i * 71 + 2) & 0xFF, (i * 43 + 19) & 0xFF)
    for i in range(20)) + """};
"""

# 常量表中间插一行「构造形态」：那就不再是纯数据，必须重新命中（说明跳过判据没有放宽到吃掉构造点）
SELFTEST_HEX_TABLE_WITH_CTOR = """\
extern const unsigned char kPayload[] = {
""" + "".join("    0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x,\n" % (
    (i * 37 + 11) & 0xFF, (i * 53 + 7) & 0xFF, 0xe9, (i * 91 + 3) & 0xFF,
    (i * 17 + 5) & 0xFF, (i * 29 + 13) & 0xFF, (i * 71 + 2) & 0xFF, (i * 43 + 19) & 0xFF)
    for i in range(10)) + """    std::vector<uint8_t> frame = { 0xb8, 0x02, 0x04, 0x00 };
""" + "".join("    0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x, 0x%02x,\n" % (
    (i * 37 + 11) & 0xFF, (i * 53 + 7) & 0xFF, 0xe9, (i * 91 + 3) & 0xFF,
    (i * 17 + 5) & 0xFF, (i * 29 + 13) & 0xFF, (i * 71 + 2) & 0xFF, (i * 43 + 19) & 0xFF)
    for i in range(10, 20)) + """};
"""

# 手写多行裸帧：纯 hex 行但不足 PURE_HEX_BLOCK_MIN 行，仍属「在代码里手写包 ID」，必须继续抓
SELFTEST_HANDWRITTEN_RAW = """\
void ClientInstance::respawn() {
    std::vector<uint8_t> abcd = {
        0xb8, 0x02, 0x04, 0x00,
    };
    conn->WritePacket(abcd);
    std::vector<uint8_t> other = { 0xb8, 0x02 };
}
"""

# 刚好卡在门槛上的纯 hex 段（PURE_HEX_BLOCK_MIN-1 行）不得被当成常量表放掉
# 只有第 1 行带 0xB8 0x02，其余是不会有该字节对的纯 hex 行 —— 期望恰好 1 条 FAIL
SELFTEST_HEX_NEAR_THRESHOLD = """\
void f() {
    pad(0x11);
    pad(0x22);
    0xb8, 0x02, 0x04, 0x00,
""" + "".join("    0x%02x, 0x11, 0x22, 0x33,\n" % (0x40 + i)
             for i in range(PURE_HEX_BLOCK_MIN - 2)) + """    pad(0x33);
}
"""

# 门槛边界（跳过侧）：恰好 PURE_HEX_BLOCK_MIN 行纯 hex 必须被跳过。
# 与样例14（差一行不跳过）配对，把判据里的 ">=" 钉死 —— 写成 ">" 时样例15会挂。
SELFTEST_HEX_EXACT_THRESHOLD = """\
extern const unsigned char kPayload[] = {
    0x10, 0x20, 0x30, 0x40,
    0x50, 0x60, 0x70, 0x80,
    0x90, 0xa0, 0xb0, 0xc0,
    0x11, 0x21, 0x31, 0x41,
    0xb8, 0x02, 0x04, 0x00,
    0x12, 0x22, 0x32, 0x42,
    0x13, 0x23, 0x33, 0x43,
    0x14, 0x24, 0x34, 0x44,
};
"""


def selftest():
    print("=== 自检（阳性对照）===")
    bad = 0

    f = check_sources({"Core/CallbackManager.cpp": SELFTEST_CLEAN})
    ok = [x for x in f if x[0] == "OK"] and not [x for x in f if x[0] == "FAIL"]
    print("  样例 1 干净白名单点   -> %s（%d 条）" % ("通过" if ok else "不通过", len(f)))
    bad += 0 if ok else 1

    f = check_sources({"Core/ClientInstance.h": SELFTEST_BAD_RAW})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例 2 裸帧字节(旧缺陷) -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    f = check_sources({"Core/SomeOtherCallback.cpp": SELFTEST_BAD_SITE})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例 3 白名单外发包点 -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    # 反例：承重注释里出现同样的字节，不该被判缺陷
    f = check_sources({"Core/ClientInstance.h":
                       "// 原来发 { 0xb8,0x02,0x04,0x00 } 是错的\nvoid f() {}\n"})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例 4 注释里的反例   -> %s（%d 条 FAIL，期望 0）"
          % ("通过" if not hit else "不通过", len(hit)))
    bad += 0 if not hit else 1

    f = check_sources({"Core/CallbackManager.cpp": SELFTEST_BAD_KIND})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例 5 类型错配       -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    # 反例：构造点之后无 Type 赋值 = 无法判定，必须 FAIL 而不是静默放过
    f = check_sources({"Core/CallbackManager.cpp":
                       "void CallbackManager::onItemRegistry() {\n    ServerboundLoadingScreen s;\n}\n"})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例 6 无 Type 赋值   -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    # 缺陷 ② 的正反面：无守卫必须 FAIL、有守卫必须 OK
    f = check_sources({"Core/CallbackManager.cpp": SELFTEST_DIM_UNGUARDED})
    hit = [x for x in f if x[0] == "FAIL" and GUARD_TOKEN in x[3]]
    print("  样例 7 维度切换无守卫 -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    f = check_sources({"Core/CallbackManager.cpp": SELFTEST_DIM_GUARDED})
    ok = [x for x in f if x[0] == "OK"]
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例 8 维度切换有守卫 -> %s（%d 条 OK / %d 条 FAIL，期望 2/0）"
          % ("通过" if (len(ok) == 2 and not hit) else "不通过", len(ok), len(hit)))
    bad += 0 if (len(ok) == 2 and not hit) else 1

    # 守卫块闭合后构造：回溯必须在 } 处停下
    f = check_sources({"Core/CallbackManager.cpp": SELFTEST_DIM_GUARD_CLOSED})
    hit = [x for x in f if x[0] == "FAIL" and GUARD_TOKEN in x[3]]
    print("  样例 9 守卫已闭合     -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    # 注释里的守卫不算守卫（承重注释误报的反例）
    f = check_sources({"Core/CallbackManager.cpp": SELFTEST_DIM_COMMENT_ONLY})
    hit = [x for x in f if x[0] == "FAIL" and GUARD_TOKEN in x[3]]
    print("  样例10 守卫仅在注释   -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    # 大块常量表里的 0xB8 0x02 是载荷字节，不是发包点 -> 期望 0 条 FAIL
    f = check_sources({"Python/python_compat_bundle.cpp": SELFTEST_HEX_TABLE})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例11 常量表里的0xB8,0x02 -> %s（%d 条 FAIL，期望 0；实况复现 python_compat_bundle.cpp:2868）"
          % ("通过" if not hit else "不通过", len(hit)))
    bad += 0 if not hit else 1

    # 常量表中间插一行构造形态 -> 必须重新命中（跳过判据不能把构造点一起吃掉）
    f = check_sources({"Core/CallbackManager.cpp": SELFTEST_HEX_TABLE_WITH_CTOR})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例12 常量表里插构造点 -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    # 手写多行裸帧（纯 hex 行但不足门槛）仍须抓到
    f = check_sources({"Core/ClientInstance.h": SELFTEST_HANDWRITTEN_RAW})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例13 手写多行裸帧     -> %s（%d 条 FAIL）" % ("通过" if hit else "不通过", len(hit)))
    bad += 0 if hit else 1

    # 门槛边界：PURE_HEX_BLOCK_MIN-1 行纯 hex 不算常量表
    f = check_sources({"Core/ClientInstance.h": SELFTEST_HEX_NEAR_THRESHOLD})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例14 差一行到门槛     -> %s（%d 条 FAIL，期望 1：不足 %d 行不算常量表）"
          % ("通过" if hit else "不通过", len(hit), PURE_HEX_BLOCK_MIN))
    bad += 0 if hit else 1

    # 门槛边界（跳过侧）：恰好 PURE_HEX_BLOCK_MIN 行 -> 必须被跳过
    f = check_sources({"Python/python_compat_bundle.cpp": SELFTEST_HEX_EXACT_THRESHOLD})
    hit = [x for x in f if x[0] == "FAIL"]
    print("  样例15 恰好到门槛     -> %s（%d 条 FAIL，期望 0：%d 行即算常量表）"
          % ("通过" if not hit else "不通过", len(hit), PURE_HEX_BLOCK_MIN))
    bad += 0 if not hit else 1

    print("自检结论：%s" % ("全部通过" if bad == 0 else "有 %d 项不通过" % bad))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    srcs = collect_sources()
    findings = check_sources(srcs)
    n_ok_marker = len([f for f in findings if f[0] == "OK"])
    print("白名单（唯一允许发加载屏包的位置）：")
    for rel, fns in sorted(WHITELIST.items()):
        print("    %s -> %s" % (rel, ", ".join(sorted(fns))))
    print()
    rc = report(findings, len(srcs), n_ok_marker)
    if rc == 0:
        print("\nOK：加载屏发包点全部落在白名单内，无裸帧字节。")
    return rc


if __name__ == "__main__":
    sys.exit(main())
