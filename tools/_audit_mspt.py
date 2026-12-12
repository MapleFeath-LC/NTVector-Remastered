# -*- coding: utf-8 -*-
"""MSPT / on_quit_game 审计：把本轮新增的两条能力钉死，防止后续重构静默拆断。

背景
----
本轮用户要求三件事，其中两件落在这条链路上：
  ① 新增「获取 mspt」——语义裁定为**两者都要**（本机 tick 耗时 + 服务端 1000/TPS）；
  ② 优化 tps —— 值为 0 时显示「未完成计算」（而非 0.0）；
  ③ 退出游戏触发 on_quit_game 事件（只通知，不退出进程）。

这三件事都有同一个失效模式：**看起来做了、实际不在链路上**（项目方法论 ⑦b）。
例如 tps 改成返回字符串后，若 `NeoGetServerMspt` 没有被 `tools.mspt` 调用，
或 `SetQuitGameHandle` 只定义没人注册，功能就会静默不生效而编译照过。

五条不变量
---------
  A. MSPT_WIRING —— 服务端 MSPT 必须三件套齐备：
       NeoGetServerMspt 的**声明**（NeoLib.h）+ **定义**（NeoLib.cpp）+
       **调用点**（PythonToolsWrapper.cpp 的 tools.mspt）。缺任一半 = LNK2001
       或「有实现零调用」。

  B. MSPT_SENTINEL —— TPS <= 0 时必须返回 **-1.0**（未完成计算哨兵），
       且实现里不得出现 `return 0.0`（那会被误读成「服务端每刻 0ms」）。
       同时 `1000.0 / tps` 的除法必须在 tps > 0 的分支内（否则除零）。

  C. TPS_NOT_ZERO —— tools.tps() 在值 <= 0 时必须返回**字符串**（"未完成计算"），
       不得返回 0.0。判据落在「lambda 体内同时出现 <= 0 判断与 py::str 返回」。

  D. QUIT_EVENT —— on_quit_game 必须四环闭合：
       ① Core 侧有钩子成员 + setter（ClientInstance.h）
       ② quitGame 在**拆线之前**调用钩子（ClientInstance.cpp
          —— 调用位置的行号必须小于 disconnect() 首次出现的行号）
       ③ 已依赖 Python 的层**真的注册**了钩子（CallbackManager.cpp 调
          SetQuitGameHandle）—— 只定义不注册 = 零调用点
       ④ 事件名写作字符串字面量 "on_quit_game"

  E. FLOOR —— 扫真实文件时至少要看到这么多命中，否则判定「检查器根本没看进东西」
       （项目方法论 ⑨b：0 问题须先证明检查器真看了东西）。

  F. RAW_TEXT —— ParseGameRawText（移植自 neomega minecraft/lang/rawtext.go:18）
       必须：① StringSplitUtils.h 有定义；② PythonToolsWrapper.cpp 有调用点；
       ③ 解析失败/非 rawtext 结构时**原样返回入参**（>= 2 处 return str;，
          而不是抛异常或返回空串）；④ 有递归深度上限；⑤ 解析路径内不得 throw
          （外部数据不可信，抛异常会把接收线程带走）。

  G. MSPT_ROUND2 —— tools.mspt() 的**每个服务端耗时字段**（server_ms*，target_ms
       常量基准除外）右值都必须经 2 位小数舍入助手 r2()，且助手本体是
       `std::round(x * 100.0) / 100.0`。失效模式：后续重构只调字段算法、忘了套
       r2()，返回值就退回 15 位浮点（展示抖动，且与 .pyi 承诺的「保留 2 位小数」
       不一致），而编译照过 —— 与 A 同类的「看起来做了」。
       ⚠ 第 101 轮：字段族由「local_ms / work_* / server_ms*」收窄为「server_ms*」
       （本机口径已删除），并加**反向断言** —— local_ms / work_* 不得复活。

用法：
    python tools/_audit_mspt.py              # 扫真实源码
    python tools/_audit_mspt.py --selftest   # 阳性对照（检查器本身是否有效）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

CLIENT_H    = "Core/ClientInstance.h"
CLIENT_CPP  = "Core/ClientInstance.cpp"
NEOLIB_H    = "Core/NeoLib.h"
NEOLIB_CPP  = "Core/NeoLib.cpp"
TOOLS_CPP   = "Python/PythonToolsWrapper.cpp"
CALLBACK_CPP = "Core/CallbackManager.cpp"
SPLIT_H     = "Core/StringSplitUtils.h"


def read(rel):
    p = os.path.join(APP, rel.replace("/", os.sep))
    if not os.path.exists(p):
        return ""
    # 构建/源码可能带 BOM，用 utf-8-sig 宽容解码（项目方法论 ⑨c 第 1 条）。
    with io.open(p, "r", encoding="utf-8-sig", errors="replace") as f:
        return f.read()


def strip_comments(src):
    """剥掉 // 与 /* */ 注释，但保留行结构（换行数不变，便于行号对齐）。"""
    out = []
    i = 0
    n = len(src)
    in_line = False
    in_block = False
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if in_line:
            if c == "\n":
                in_line = False
                out.append(c)
            else:
                out.append(" ")
            i += 1
            continue
        if in_block:
            if c == "*" and nxt == "/":
                in_block = False
                out.append("  ")
                i += 2
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        if c == "/" and nxt == "/":
            in_line = True
            out.append("  ")
            i += 2
            continue
        if c == "/" and nxt == "*":
            in_block = True
            out.append("  ")
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def line_of(src, needle, start=0):
    """needle 首次出现的 1-based 行号；找不到返回 -1。"""
    idx = src.find(needle, start)
    if idx < 0:
        return -1
    return src.count("\n", 0, idx) + 1


class Checker:
    def __init__(self):
        self.fails = []
        self.warns = []
        self.hits = 0

    def fail(self, tag, msg):
        self.fails.append("[FAIL][%s] %s" % (tag, msg))

    def warn(self, tag, msg):
        self.warns.append("[WARN][%s] %s" % (tag, msg))

    def check_A(self):
        h = strip_comments(read(NEOLIB_H))
        cpp = strip_comments(read(NEOLIB_CPP))
        tools = strip_comments(read(TOOLS_CPP))

        decl = re.search(r"\bdouble\s+NeoGetServerMspt\s*\(\s*void\s*\)\s*;", h)
        defn = re.search(r"\bdouble\s+NeoGetServerMspt\s*\(\s*void\s*\)\s*\{", cpp)
        call = re.search(r"NeoGetServerMspt\s*\(\s*\)", tools)

        if not decl:
            self.fail("MSPT_WIRING", "NeoLib.h 缺 NeoGetServerMspt 声明")
        else:
            self.hits += 1
        if not defn:
            self.fail("MSPT_WIRING", "NeoLib.cpp 缺 NeoGetServerMspt 定义（会 LNK2001）")
        else:
            self.hits += 1
        if not call:
            self.fail("MSPT_WIRING",
                      "PythonToolsWrapper.cpp 无 NeoGetServerMspt() 调用点（有实现零调用）")
        else:
            self.hits += 1

    def check_B(self):
        cpp = strip_comments(read(NEOLIB_CPP))
        # 取出 NeoGetServerMspt 的函数体（配平大括号）
        m = re.search(r"\bdouble\s+NeoGetServerMspt\s*\(\s*void\s*\)\s*\{", cpp)
        if not m:
            self.fail("MSPT_SENTINEL", "找不到 NeoGetServerMspt 定义，无法判哨兵值")
            return
        body = _brace_body(cpp, m.end() - 1)
        self.hits += 1

        if not re.search(r"return\s+-1\.0\s*;", body):
            self.fail("MSPT_SENTINEL",
                      "TPS<=0 分支未返回 -1.0（哨兵缺失；-1 表示「未完成计算」）")
        else:
            self.hits += 1

        if re.search(r"return\s+0\.0\s*;", body):
            self.fail("MSPT_SENTINEL",
                      "实现里出现 return 0.0（会被误读成「服务端每刻 0ms」）")

        # 除法必须在 tps > 0 守卫之后
        div = re.search(r"1000\.0\s*/\s*tps", body)
        if not div:
            self.fail("MSPT_SENTINEL", "未见 1000.0 / tps 的换算")
        else:
            guard = re.search(r"tps\s*<=\s*0\.0", body)
            if not guard or guard.start() > div.start():
                self.fail("MSPT_SENTINEL",
                          "1000.0/tps 的除法**未**出现在 tps<=0 守卫之后（有除零风险）")
            else:
                self.hits += 1

    def check_C(self):
        tools = strip_comments(read(TOOLS_CPP))
        m = re.search(r'm\.def\(\s*"tps"\s*,', tools)
        if not m:
            self.fail("TPS_NOT_ZERO", "找不到 tools 的 tps 注册")
            return
        # 抓到下一个 m.def( 之前
        nxt = tools.find("m.def(", m.end())
        seg = tools[m.end(): nxt if nxt > 0 else len(tools)]
        self.hits += 1

        if not re.search(r"<=\s*0\.0|==\s*0\.0|<=\s*0\b", seg):
            self.fail("TPS_NOT_ZERO", "tps() 内未见「值 <= 0」判断")
        else:
            self.hits += 1
        if not re.search(r"py::str\s*\(", seg):
            self.fail("TPS_NOT_ZERO",
                      "tps() 在 0 时未返回字符串（应 py::str(\"未完成计算\")）")
        else:
            self.hits += 1
        if re.search(r"return\s+py::cast\s*\(\s*0\.0\s*\)", seg):
            self.fail("TPS_NOT_ZERO", "tps() 把 0.0 当正常值返回")

    def check_D(self):
        h = strip_comments(read(CLIENT_H))
        cpp = strip_comments(read(CLIENT_CPP))
        cb = strip_comments(read(CALLBACK_CPP))

        if not re.search(r"std::function\s*<\s*void\s*\(\s*const\s+std::string\s*&\s*,\s*bool\s*\)\s*>\s+m_quitGameHandel",
                         h):
            self.fail("QUIT_EVENT", "ClientInstance.h 缺 m_quitGameHandel 钩子成员")
        else:
            self.hits += 1
        if not re.search(r"void\s+SetQuitGameHandle\s*\(", h):
            self.fail("QUIT_EVENT", "ClientInstance.h 缺 SetQuitGameHandle 声明")
        else:
            self.hits += 1

        # quitGame 内：钩子调用必须早于 disconnect()。
        # ⚠ 第 65 轮起钩子读取走 takeQuitGameHandle()（锁内取副本，修复跨线程数据
        #   竞争），不再裸读 m_quitGameHandel —— 判据跟随新形态（更严的锁/裸读
        #   检查见 tools/_audit_crash.py 的 QUIT_HOOK_LOCK）。
        mg = re.search(r"bool\s+ClientInstance::quitGame\s*\(", cpp)
        if not mg:
            self.fail("QUIT_EVENT", "找不到 ClientInstance::quitGame 定义")
        else:
            body = _brace_body(cpp, cpp.find("{", mg.end()))
            hook = body.find("takeQuitGameHandle")
            disc = body.find("disconnect()")
            if hook < 0:
                self.fail("QUIT_EVENT", "quitGame 内未调用 takeQuitGameHandle")
            elif disc >= 0 and hook > disc:
                self.fail("QUIT_EVENT",
                          "钩子调用出现在 disconnect() 之后（应在拆线**之前**）")
            else:
                self.hits += 1
                if re.search(r"handel\s*\(\s*message\s*,", body):
                    self.hits += 1
                else:
                    self.warn("QUIT_EVENT", "钩子实参未见 (message, ...)，请人工确认")

        if not re.search(r"SetQuitGameHandle\s*\(", cb):
            self.fail("QUIT_EVENT",
                      "CallbackManager.cpp 未注册钩子（零调用点 ⇒ 事件永不触发）")
        else:
            self.hits += 1
        if not re.search(r'"on_quit_game"', cb) and not re.search(r"'on_quit_game'", cb):
            self.fail("QUIT_EVENT", "CallbackManager.cpp 未见事件名 \"on_quit_game\"")
        else:
            self.hits += 1

    def check_E(self, floor):
        if self.hits < floor:
            self.fail("FLOOR",
                      "命中数 %d < 地板 %d（检查器很可能没看进东西）" % (self.hits, floor))

    def check_F(self):
        """RAW_TEXT —— ParseGameRawText 必须四件套齐备且契约保守。

        移植自 neomega minecraft/lang/rawtext.go:18。失效模式同 A：定义在但没人调，
        或「解析失败」分支被改成 throw（外部数据不可信，抛异常会把整条接收线程带走）。
        """
        h = strip_comments(read(SPLIT_H))
        tools = strip_comments(read(TOOLS_CPP))

        if not re.search(r"\bstd::string\s+ParseGameRawText\s*\(", h):
            self.fail("RAW_TEXT", "StringSplitUtils.h 缺 ParseGameRawText 声明")
        else:
            self.hits += 1

        if not re.search(r"ParseGameRawText\s*\(", tools):
            self.fail("RAW_TEXT",
                      "PythonToolsWrapper.cpp 无 ParseGameRawText 调用点（有实现零调用）")
        else:
            self.hits += 1

        # 契约：解析失败必须原样返回入参，而不是抛异常 / 返回空串。
        m = re.search(r"\bstd::string\s+ParseGameRawText\s*\(", h)
        if m:
            body = _brace_body(h, h.find("{", m.end()))
            # 至少两处 `return str;`（解析失败 + 非 rawtext 结构）
            n_ret_str = len(re.findall(r"return\s+str\s*;", body))
            if n_ret_str < 2:
                self.fail("RAW_TEXT",
                          "解析失败/非 rawtext 结构时未原样返回入参（找到 %d 处 return str;，期望 >= 2）"
                          % n_ret_str)
            else:
                self.hits += 1
            # ⚠ 判据必须落在**代码**上：kMaxRawTextDepth 在注释里也被提到
            # （"递归深度上限 kMaxRawTextDepth..."），直接 grep 原文件会被注释误判为「有」。
            # 故这里查已被 strip_comments 抹掉的版本，且要求是**定义**形态。
            if not re.search(r"constexpr\s+int\s+kMaxRawTextDepth\s*=", h):
                self.fail("RAW_TEXT", "未见嵌套深度上限定义（畸形载荷可耗尽栈）")
            else:
                self.hits += 1
            if re.search(r"\bthrow\b", body):
                self.fail("RAW_TEXT",
                          "解析路径内出现 throw（外部数据不可信，应降级返回）")
        else:
            self.fail("RAW_TEXT", "找不到 ParseGameRawText 定义，无法判契约")

    def check_G(self):
        """MSPT_ROUND2 —— 所有耗时字段必须四舍五入到 2 位小数（见文件头 G）。

        第 101 轮起字段族收窄为**服务端口径**：原 local_ms（本机心跳间隔）与
        work_*（本机纯 tick 执行耗时）已删除 ⇒ 字段族 = server_ms*（8 个）。
        判据落在**代码**而非注释上：先确认舍入助手本体是 2 位小数，
        再逐个抠 `d["<字段>"] = <右值>;` 的赋值，要求 server_ms* 字段
        （target_ms 是常量基准，天然满足）的右值里出现 r2(。

        ⚠ 同时**反向断言**：local_ms / work_* 不得复活（第 97 轮教训 —— 删功能
        必须同步改守门器，且「不得存在 X」也要做成判据 + 一条只能被它抓到的变异）。
        """
        tools = strip_comments(read(TOOLS_CPP))
        m = re.search(r'm\.def\(\s*"mspt"\s*,', tools)
        if not m:
            self.fail("MSPT_ROUND2", "找不到 tools 的 mspt 注册")
            return
        nxt = tools.find("m.def(", m.end())
        seg = tools[m.end(): nxt if nxt > 0 else len(tools)]
        self.hits += 1

        if not re.search(r"std::round\s*\(\s*x\s*\*\s*100\.0\s*\)\s*/\s*100\.0", seg):
            self.fail("MSPT_ROUND2",
                      "未见 2 位小数舍入助手（要求 std::round(x * 100.0) / 100.0）")
        else:
            self.hits += 1

        pairs = re.findall(r'd\[\s*"([A-Za-z_][A-Za-z0-9_]*)"\s*\]\s*=\s*([^;\n]+);', seg)
        # 耗时字段族 = server_ms*（第 101 轮起只保留服务端口径）。
        # ⚠ 不能只看 `_ms`/`_us` 后缀 —— server_ms_instant / _ewma / _min / _max /
        #   _avg_1m / _avg_5m / _avg_10m 这些后缀不是 _ms，会漏判。
        #   target_ms 是常量基准，不在族内。
        def _is_time(k):
            return k.startswith("server_ms")

        time_fields = [(k, v) for k, v in pairs if _is_time(k)]
        if len(time_fields) < 8:
            # mspt 的服务端字段：server_ms / _instant / _ewma / _min / _max
            #                     + _avg_1m / _avg_5m / _avg_10m = 8 个。
            self.fail("MSPT_ROUND2",
                      "耗时字段只抠到 %d 个（期望 >= 8，字段被删或改名？）"
                      % len(time_fields))
        else:
            self.hits += 1

        unwrapped = [k for k, v in time_fields if "r2(" not in v]
        if unwrapped:
            self.fail("MSPT_ROUND2",
                      "耗时字段未套 2 位小数舍入：%s" % ", ".join(sorted(unwrapped)))
        else:
            self.hits += 1

        # 反向断言：本机口径不得复活（第 101 轮删除 local_ms / work_*）。
        revived = [k for k, _ in pairs if k == "local_ms" or k.startswith("work_")]
        if revived:
            self.fail("MSPT_ROUND2",
                      "本机 MSPT 口径已删除，但 mspt() 里又出现：%s"
                      % ", ".join(sorted(revived)))
        else:
            self.hits += 1

    def run(self, floor=14):
        self.check_A()
        self.check_B()
        self.check_C()
        self.check_D()
        self.check_F()
        self.check_G()
        self.check_E(floor)
        return self


def _brace_body(src, open_brace_idx):
    """从 '{' 开始配平，返回体内文本（不含最外层大括号）。"""
    depth = 0
    i = open_brace_idx
    n = len(src)
    while i < n:
        c = src[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return src[open_brace_idx + 1: i]
        i += 1
    return src[open_brace_idx + 1:]


# ---------------------- 自检（阳性对照） ----------------------
SELFTEST_CASES = [
    # (名称, 变更源文件相对路径, 做的事情, 期望是否 FAIL)
    ("撤掉 NeoLib.h 的声明", NEOLIB_H,
     lambda s: s.replace("double NeoGetServerMspt(void);", ""), True),
    ("撤掉 tools 的调用点", TOOLS_CPP,
     lambda s: s.replace("NeoGetServerMspt()", "0.0"), True),
    ("哨兵 -1.0 改成 0.0", NEOLIB_CPP,
     lambda s: s.replace("return -1.0;", "return 0.0;"), True),
    ("tps 改回返回 0.0", TOOLS_CPP,
     lambda s: s.replace('return py::str("未完成计算");', "return py::cast(0.0);"), True),
    ("撤掉 CallbackManager 的注册", CALLBACK_CPP,
     lambda s: s.replace("ci->SetQuitGameHandle(", "/*removed*/ ("), True),
    ("事件名改错", CALLBACK_CPP,
     lambda s: s.replace('"on_quit_game"', '"on_quit_game_TYPO"'), True),
    ("撤掉 ParseGameRawText 调用点", TOOLS_CPP,
     lambda s: s.replace("StringSplitUtils::ParseGameRawText(raw)",
                         "raw  /*removed*/"), True),
    ("rawtext 解析失败改成抛异常", SPLIT_H,
     lambda s: s.replace("return str;                      // 解析失败：原样返回（不抛、不崩）",
                         "throw std::runtime_error(\"bad json\");"), True),
    ("撤掉 rawtext 深度上限", SPLIT_H,
     lambda s: s.replace("static constexpr int kMaxRawTextDepth = 8;",
                         "static constexpr int kNoLimitAtAll = 8;"), True),
    ("mspt 某个服务端字段丢掉舍入", TOOLS_CPP,
     lambda s: s.replace('d["server_ms_ewma"]    = r2(msOf(r.ewma));',
                         'd["server_ms_ewma"]    = msOf(r.ewma);'), True),
    ("mspt 舍入改成 1 位小数", TOOLS_CPP,
     lambda s: s.replace("std::round(x * 100.0) / 100.0", "std::round(x * 10.0) / 10.0"),
     True),
    ("mspt 复活本机 local_ms 口径", TOOLS_CPP,
     lambda s: s.replace('d["ok"]                = r.ready;               // 服务端 MSPT 是否已算出',
                         'd["ok"] = r.ready; d["local_ms"] = r2(0.0);'), True),
    ("原样不动", None, None, False),
]


def selftest():
    """对每个自检用例：在内存里改一份副本，跑检查器，比对期望。

    做法：把改动写进临时覆盖表，read() 优先取覆盖。
    这样不需要真的改磁盘文件，能安全地反复跑。
    """
    global _OVERRIDE
    ok = 0
    total = 0
    for name, rel, fn, want_fail in SELFTEST_CASES:
        total += 1
        _OVERRIDE = {}
        if rel is not None and fn is not None:
            orig = read(rel)
            _OVERRIDE[rel] = fn(orig)
        c = Checker().run(floor=0)   # 自检不看地板（地板是「看没看见」的检查）
        got_fail = (len(c.fails) > 0)
        _OVERRIDE = {}
        status = "OK " if got_fail == want_fail else "!! "
        if got_fail == want_fail:
            ok += 1
        print("  %s %-28s want_fail=%-5s got=%-5s (%d fails)"
              % (status, name, want_fail, got_fail, len(c.fails)))
    print("自检：%d/%d 通过" % (ok, total))
    return 0 if ok == total else 1


_OVERRIDE = {}


def read(rel):   # noqa: F811  —— 覆盖式重读（供自检用）
    if rel in _OVERRIDE:
        return _OVERRIDE[rel]
    p = os.path.join(APP, rel.replace("/", os.sep))
    if not os.path.exists(p):
        return ""
    with io.open(p, "r", encoding="utf-8-sig", errors="replace") as f:
        return f.read()


def main():
    if "--selftest" in sys.argv:
        return selftest()

    c = Checker().run(floor=14)
    print("=== MSPT / on_quit_game 审计（真实源码）===")
    print("扫描：NeoLib.{h,cpp} / ClientInstance.{h,cpp} / PythonToolsWrapper.cpp / CallbackManager.cpp")
    print("命中数 = %d" % c.hits)
    for m in c.fails:
        print(m)
    for m in c.warns:
        print(m)
    print("FAIL = %d 处 | WARN = %d 处" % (len(c.fails), len(c.warns)))
    return 1 if c.fails else 0


if __name__ == "__main__":
    sys.exit(main())
