#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
NeoLib C API 桥完整性守门器（第 71 轮新增，服务于账本 M25）。

## 背景（它为什么存在）

`application/Core/NeoLib.{h,cpp}` 是「neomega C API 桥」的原生实现：
头文件里 `extern "C"` 声明了 195 个导出（ToolDelta 侧经 ctypes 调用），
实现全在 NeoLib.cpp。这个文件历史上出过**两类记账偏差**（见账本 §十四）：

  1. 账本记「73 空桩须授权」，实测**纯空桩 = 0** —— 那是第 61 轮的快照被当成现状；
  2. 8 个占位（`warn_once(...) + 假返回`）长期以「部分实现」挂着，
     而它们与「未实现」在报告里长得一模一样，只能靠人肉 grep。

所以本检查器把两件事变成机器判据：
  * **声明的必须有定义**（A 类）：头里有 `;` 声明、cpp 里找不到函数体 ⇒ 链接期 LNK2019 或
    运行期假契约，二者都是硬缺陷。
  * **占位必须是白名单里的**（C 类）：`warn_once(` 是「未实现占位」的标记串。
    允许残留的每一处都必须在 `WARN_ONCE_ALLOW` 里带理由；出现新的（或旧的没删干净）
    一律 FAIL。M25 的目标就是把这个白名单清空到只剩与 M25 无关的那一处。

## 判据

| 类 | 判据 | 期望 |
|----|------|------|
| A  | NeoLib.h 的 `extern "C"` 声明中，名字在 NeoLib.cpp 里找不到函数体 | 0 |
| B  | NeoLib.cpp 顶层的**非 static** 函数定义，NeoLib.h 里没有声明 | 0 |
| C  | `warn_once(` 出现处（定义处除外）不在白名单 | 0 |
| D  | 「纯空桩」函数体（去掉注释后仅剩一条 `return <常量>;`）| 0 |
| E  | 扫描面地板：声明的 C API 数 ≥ 180 | 必须成立 |

E 类地板是防「扫描面塌陷」：一旦正则被改坏、扫出 0 个函数，
A/B/C/D 全部「零问题」，报告会假装通过。地板值取当前实际值的 90% 左右。

## 自检 + 阳性对照

`--selftest` 在系统临时目录里造四组迷你工程，必须分别落在预期类别：
  ① 声明+定义齐全        → 全清
  ② 头里有声明、cpp 没有 → A 命中
  ③ 定义是 warn_once 占位 → C 命中
  ④ 定义是纯空桩          → D 命中
四组预期必须**全部**成立，否则本检查器不可信（报告里会打印 SELFTEST FAIL）。

用法：
  python tools/_audit_neolib_api.py              # 正式检查，写 tools/_neolib_api_report.txt
  python tools/_audit_neolib_api.py --selftest   # 只跑阳性对照
退出码：0 = 通过；1 = 有 FAIL。
"""
import os
import re
import sys
import shutil
import tempfile

ROOT = r"E:/source_code/Vector_312/Vector"
HDR = os.path.join(ROOT, "application", "Core", "NeoLib.h")
CPP = os.path.join(ROOT, "application", "Core", "NeoLib.cpp")
REPORT = os.path.join(ROOT, "tools", "_neolib_api_report.txt")

# ---- C 类白名单：允许残留的 `warn_once(` 及其理由 ----
# 键 = 包含该调用的函数名；值 = 为什么它必须留下（而不是被实现）。
WARN_ONCE_ALLOW = {
    "send_raw_packet":
        "不是占位：这是 SendGamePacket 家族对「packetID 越界(>255)」的**参数校验**告警，"
        "与「功能未实现」无关。函数本身有完整实现。",
}

# ---- 扫描面地板（E 类）----
# 第 84 轮：拉式事件队列（EventPoll/OmitEvent/ConsumeXxx/NeoOmegaPush*）与
# 软调用总线（SoftCall/SoftListen/SoftReg/SoftPub/FinishSoftCall 及其包装）
# 共 30+ 个 C API 声明随之下线，声明面由 167 降到 ~153，故地板由 180 下调。
FLOOR_DECLARED = 140

# ---- 返回类型词表（用于把「函数名(」从任意 `xxx(` 里认出来）----
RET_TOKENS = {
    "void", "char", "int", "long", "short", "unsigned", "signed", "double", "float", "bool",
    "size_t", "int8_t", "int16_t", "int32_t", "int64_t",
    "uint8_t", "uint16_t", "uint32_t", "uint64_t",
}


RET_TOKENS = RET_TOKENS | {
    "NEOBytesReturn", "NEOTranslateChunkNBTReturn", "NEOLoadBlobCacheReturn",
}

# 语句关键字：`if (` / `for (` / `while (` / `sizeof (` 之类绝不能被当成函数声明。
KEYWORDS = {
    "if", "for", "while", "switch", "return", "sizeof", "catch", "throw", "decltype",
    "static_assert", "alignof", "alignas", "noexcept", "operator", "and", "or", "not",
    "extern", "define", "include", "pragma", "elif", "else",
}


def _is_ret_token(tok: str) -> bool:
    return tok in RET_TOKENS or tok.startswith("NEO") or tok.startswith("Go")


def strip_comments(s: str) -> str:
    """去掉 /* */ 与 // 注释（**保留换行**，否则行号与 `^` 锚点全乱）。"""
    out = []
    i, n = 0, len(s)
    while i < n:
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
        elif s[i] == '"':
            # 字符串字面量：原样保留（含里面的 // 与 /*，例如 warn_once("a // b")）
            j = i + 1
            while j < n:
                if s[j] == "\\":
                    j += 2
                    continue
                if s[j] == '"' or s[j] == "\n":
                    j += 1
                    break
                j += 1
            out.append(s[i:j])
            i = j
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def strip_strings(s: str) -> str:
    """把字符串字面量替换成 "" —— 判「函数体是不是纯空桩」时必须先去掉字符串，
    否则 `return strdup_alloc("slot is empty");` 会被误当成「有实现」。"""
    return re.sub(r'"(?:\\.|[^"\\\n])*"', '""', s)


def parse_declarations(header_text: str):
    """返回 (名字集合, 名字->返回类型) —— 头文件 `extern "C"` 内的函数声明。"""
    txt = strip_comments(header_text)
    # 只要 extern "C" 块内的内容
    m = re.search(r'extern\s+"C"\s*\{', txt)
    if m:
        txt = txt[m.end():]
    flat = re.sub(r"\s+", " ", txt)
    decls = {}
    for mm in re.finditer(r"([A-Za-z_]\w*)\s*\(([^();]*)\)\s*;", flat):
        name = mm.group(1)
        if name in KEYWORDS:
            continue
        pre = flat[:mm.start(1)].rstrip()
        # 排除 `#define xxx(` 之类的伪函数（宏参数表不是函数声明）
        if pre.endswith("#define") or "#define" in pre[-60:]:
            continue
        # 名字前紧邻的两个 token 里至少一个是返回类型；
        # ⚠ 不能用「最后一个 token」单判：`extern "C" {` 之后的**第一个**声明，
        #   其前缀 token 是 `{` / `"C"`（踩过：NeoOk 被漏掉，自检直接报 FAIL）。
        toks = pre.split()
        ret = ""
        for t in reversed(toks[-3:]):
            # ⚠ 必须剥掉尾部的 * / &：`char* NeoPlaceholder(` 的 token 是 `char*`，
            #   不剥就会被判成「没有返回类型」而整条漏掉（自检抓到的）。
            t = t.rstrip("*&").strip()
            if _is_ret_token(t):
                ret = t
                break
        if not ret:
            continue
        decls[name] = ret
    return decls


def anon_namespace_ranges(txt: str):
    """返回匿名命名空间 `namespace { ... }` 的字符区间列表。

    为什么必须排除：这些区间里的函数（`push_bounded` / `dup_malloc` / `is_known_player_name_locked`
    ...）是**本 TU 私有**的，本来就不该出现在 C API 头文件里 —— 不排除就会被 B 类误报。
    （踩过：第一版把 7 个内部辅助函数报成「头里无声明」。）
    """
    spans = []
    for mm in re.finditer(r"^\s*namespace\s*\{", txt, re.M):
        d = 0
        k = mm.end() - 1
        while k < len(txt):
            if txt[k] == "{":
                d += 1
            elif txt[k] == "}":
                d -= 1
                if d == 0:
                    break
            k += 1
        spans.append((mm.start(), k))
    return spans


def parse_definitions(cpp_text: str):
    """返回 (defs, spans)。defs = 名字 -> (body, ret, start)，**只含外部可见函数**；
    spans = [(start, end, name)] 含 static 与内部函数，仅用于 warn_once 归属。"""
    txt = strip_comments(cpp_text)
    anon = anon_namespace_ranges(txt)
    defs = {}
    spans = []
    # 顶格：`<ret tokens> name(` —— 用 ^ 锚点 + 允许 * 与空格
    for mm in re.finditer(r"^([A-Za-z_][A-Za-z0-9_ \*&]*?)\b([A-Za-z_]\w*)\s*\(", txt, re.M):
        retraw = mm.group(1).strip()
        name = mm.group(2)
        if not retraw.split():
            continue
        if not _is_ret_token(retraw.split()[-1].rstrip("*&").strip()):
            continue
        # 找匹配的 ')' 之后必须是 '{'，否则是声明/调用
        i = mm.end()                     # 指向 '(' 之后
        depth = 1
        while i < len(txt) and depth > 0:
            if txt[i] == "(":
                depth += 1
            elif txt[i] == ")":
                depth -= 1
            i += 1
        j = i
        while j < len(txt) and txt[j] in " \t\r\n":
            j += 1
        if j >= len(txt) or txt[j] != "{":
            continue
        # 花括号配平取函数体
        k = j
        d = 0
        while k < len(txt):
            if txt[k] == "{":
                d += 1
            elif txt[k] == "}":
                d -= 1
                if d == 0:
                    break
            k += 1
        body = txt[j + 1:k]
        spans.append((mm.start(), k, name))
        if retraw.split()[0] == "static":
            continue                       # static 辅助函数不参与 C API 对账
        if any(s <= mm.start() <= e for s, e in anon):
            continue                       # 匿名命名空间内 = 本 TU 私有
        defs[name] = (body, retraw, mm.start())
    return defs, spans


# 「吞掉未使用参数」的空语句：`(void)x;` / `(void)(x);` —— 它不构成实现，
# 但会让「纯空桩」看起来像有代码（踩过：NeoStub 自检因此漏报）。
VOID_CAST_RE = re.compile(r"\(\s*void\s*\)\s*\(?\s*[A-Za-z_]\w*\s*\)?\s*;")

# ⚠ 判据必须收窄到「return **字面量**」：
#   第 70 轮的口径是「函数体仅一条 return 常量」，但若把 `return F(x);` 也算进去，
#   所有**合法的单行转发**（GetClientPlayerPos -> GetPlayerPos、SendJsonGamePacket ->
#   send_raw_packet、GetGameSetting -> GetSettingFromServer …）都会被误报成空桩
#   —— 第一版就报了 10 个假阳性。字面量之外的表达式一律视为「有实现」。
LITERAL_RE = re.compile(
    r'^(?:nullptr|NULL|true|false|0|-?[1-9]\d*|0[xX][0-9a-fA-F]+|-?0\.0+|""|\'\w\')$')
BODY_RE = re.compile(r"^return\s+([^;{}]+);$")

# D 类白名单：函数体确实只有一条 `return <字面量>;`，但这是**协议规定的常量**，不是空桩。
STUB_ALLOW = {
    "OmegaAPIVersion":
        "返回 115 = neomega Core C API 的版本号（上游 c_api/main.go 也是硬编码常量），"
        "「返回常量」正是它的契约，不是未实现。",
}


def is_pure_stub(body: str) -> bool:
    b = strip_strings(body)
    b = VOID_CAST_RE.sub("", b).strip()
    if b == "":
        return True
    m = BODY_RE.match(b)
    if not m:
        return False
    return bool(LITERAL_RE.match(m.group(1).strip()))


def warn_once_sites(cpp_text: str, spans):
    """返回 [(函数名, 行号)] —— 出现 warn_once( 的**所属函数**（排除 warn_once 自身定义）。

    ⚠ 必须用**含 static**的 spans 做归属：白名单里的 `send_raw_packet` 是 static
    （所以不在 defs 里），只用 defs 会把它的 warn_once 归到 <top-level>，
    于是「白名单里有它」却照样报 FAIL（踩过）。
    """
    spans = sorted(spans)
    hits = []
    txt = strip_comments(cpp_text)
    for mm in re.finditer(r"\bwarn_once\s*\(", txt):
        pos = mm.start()
        owner = None
        for s, e, nm in spans:          # spans 已按起点升序：命中的最后一个就是最内层
            if s <= pos <= e:
                owner = nm
        if owner == "warn_once":
            continue                     # 定义自身
        line = txt.count("\n", 0, pos) + 1
        hits.append((owner or "<top-level>", line))
    return hits


def analyze(header_path: str, cpp_path: str):
    with open(header_path, "r", encoding="utf-8-sig") as f:
        htxt = f.read()
    with open(cpp_path, "r", encoding="utf-8-sig") as f:
        ctxt = f.read()

    decls = parse_declarations(htxt)
    defs, spans = parse_definitions(ctxt)

    # 宏生成的实现（`ABILITY_GETTER(PlayerCanBuild, ...)` / `ABILITY_SETTER(...)`）：
    # 宏体是标准样板（读 g_playersByUuid 的能力位），**确实是实现**，
    # 但静态扫描看不见函数体 —— 不认出来就会把 16 个能力读写器全部误报成 A 类
    #（踩过：第一版 A 类 16 个全是这个原因）。
    macro_defs = set()
    for mm in re.finditer(r"^\s*(?:ABILITY_GETTER|ABILITY_SETTER)\s*\(\s*([A-Za-z_]\w*)", ctxt, re.M):
        macro_defs.add(mm.group(1))

    known = set(defs) | macro_defs
    missing = sorted(n for n in decls if n not in known)                  # A 类
    undeclared = sorted(n for n in defs if n not in decls)                # B 类
    stubs = sorted(n for n, (b, _r, _s) in defs.items()
                   if is_pure_stub(b) and n not in STUB_ALLOW)            # D 类
    warns = [(nm, ln) for (nm, ln) in warn_once_sites(ctxt, spans)
             if nm not in WARN_ONCE_ALLOW]                                # C 类

    return {
        "declared": sorted(decls),
        "defined": sorted(known),
        "missing": missing,
        "undeclared": undeclared,
        "stubs": stubs,
        "warn_hits": warns,
        "macro_defs": sorted(macro_defs),
    }


# ---------------------------------------------------------------- 自检

SELFTEST_HDR = '''#pragma once
#include <stdint.h>
extern "C" {
/* 声明齐全的 */
void NeoOk(void);
/* 只有声明、没有定义（期望 A 类命中） */
int32_t NeoMissing(int32_t x);
/* 定义是占位（期望 C 类命中） */
char* NeoPlaceholder(void);
/* 定义是纯空桩（期望 D 类命中） */
int32_t NeoStub(int32_t x);
/* 由宏生成实现（期望**不**报 A 类） */
void NeoGen(void);
/* 单行转发（期望**不**报 D 类） */
char* NeoForward(void);
}
'''

SELFTEST_CPP = '''#include "NeoLib.h"

void NeoOk(void) {
    do_something_real();
    return;
}

char* NeoPlaceholder(void) {
    warn_once("not implemented yet");
    return nullptr;
}

int32_t NeoStub(int32_t x) {
    (void)x;
    return -1;
}

/* 单行转发：不是空桩（判据必须收窄到 return 字面量） */
char* NeoForward(void) { return real_getter(); }

/* 宏生成的实现：静态扫描看不见函数体，但确实是实现 */
#define ABILITY_GETTER(fn) void fn(void) { real_read_ability(); }
ABILITY_GETTER(NeoGen)

namespace {
/* 匿名命名空间内的辅助函数：本 TU 私有，**不得**报 B 类 */
int helper_private(int x) { return x + 1; }
}
'''


def selftest():
    d = tempfile.mkdtemp(prefix="neolib_audit_")
    try:
        hp = os.path.join(d, "NeoLib.h")
        cp = os.path.join(d, "NeoLib.cpp")
        with open(hp, "w", encoding="utf-8") as f:
            f.write(SELFTEST_HDR)
        with open(cp, "w", encoding="utf-8") as f:
            f.write(SELFTEST_CPP)
        r = analyze(hp, cp)
        want_decl = {"NeoOk", "NeoMissing", "NeoPlaceholder", "NeoStub", "NeoGen", "NeoForward"}
        checks = [
            ("声明的 6 个函数都被识别", set(r["declared"]) == want_decl),
            ("A 类：NeoMissing 被抓到（且只有它）", r["missing"] == ["NeoMissing"]),
            ("A 类：宏生成的 NeoGen **不**被误报", "NeoGen" not in r["missing"]),
            ("B 类：匿名命名空间的 helper_private **不**被误报",
             r["undeclared"] == [] and "helper_private" not in r["defined"]),
            ("D 类：NeoStub 被抓到", r["stubs"] == ["NeoStub"]),
            ("D 类：单行转发 NeoForward **不**被误报", "NeoForward" not in r["stubs"]),
            ("C 类：NeoPlaceholder 的 warn_once 被抓到",
             [nm for nm, _ln in r["warn_hits"]] == ["NeoPlaceholder"]),
        ]
        return checks
    finally:
        shutil.rmtree(d, ignore_errors=True)


def main():
    argv = sys.argv[1:]
    if "--selftest" in argv:
        checks = selftest()
        bad = [n for n, ok in checks if not ok]
        for n, ok in checks:
            print("  [%s] %s" % (" OK " if ok else "FAIL", n))
        print("SELFTEST %s" % ("PASS" if not bad else "FAIL"))
        return 1 if bad else 0

    res = analyze(HDR, CPP)
    lines = []
    A, B, C, D = res["missing"], res["undeclared"], res["warn_hits"], res["stubs"]
    E_ok = len(res["declared"]) >= FLOOR_DECLARED

    lines.append("NeoLib C API 桥完整性守门器报告")
    lines.append("=" * 72)
    lines.append("头文件: %s" % HDR)
    lines.append("实现  : %s" % CPP)
    lines.append("")
    lines.append("扫描面：声明 %d 个 / 定义 %d 个（其中宏生成 %d 个）（地板 %d）"
                 % (len(res["declared"]), len(res["defined"]),
                    len(res["macro_defs"]), FLOOR_DECLARED))
    lines.append("")
    lines.append("[A] 头里有声明、cpp 无定义 : %d" % len(A))
    for n in A:
        lines.append("      - %s" % n)
    lines.append("[B] cpp 有定义、头里无声明 : %d" % len(B))
    for n in B:
        lines.append("      - %s" % n)
    lines.append("[C] 非白名单 warn_once 占位 : %d" % len(C))
    for n, ln in C:
        lines.append("      - %s (NeoLib.cpp:%d)" % (n, ln))
    lines.append("[D] 纯空桩（仅一条 return 常量）: %d" % len(D))
    for n in D:
        lines.append("      - %s" % n)
    lines.append("[E] 扫描面地板 : %s" % ("OK" if E_ok else "FAIL"))
    lines.append("")
    if WARN_ONCE_ALLOW:
        lines.append("白名单（允许残留的 warn_once）：")
        for k, v in sorted(WARN_ONCE_ALLOW.items()):
            lines.append("  * %s —— %s" % (k, v))
        lines.append("")
    if STUB_ALLOW:
        lines.append("白名单（允许「只 return 常量」的函数体）：")
        for k, v in sorted(STUB_ALLOW.items()):
            lines.append("  * %s —— %s" % (k, v))
        lines.append("")
    if res["macro_defs"]:
        lines.append("宏生成（ABILITY_GETTER / ABILITY_SETTER，属于实现）：%d 个"
                     % len(res["macro_defs"]))
        lines.append("")
    lines.append("M25 目标：C 类白名单里除 send_raw_packet（参数校验）外应保持为空。")
    lines.append("")

    failed = len(A) + len(B) + len(C) + len(D) + (0 if E_ok else 1)
    lines.append("结论：%s（real = %d）" % ("PASS" if failed == 0 else "FAIL", failed))

    with open(REPORT, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
