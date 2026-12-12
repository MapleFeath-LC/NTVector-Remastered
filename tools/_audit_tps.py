# -*- coding: utf-8 -*-
"""服务端 TPS 审计：把「SetTime(10) -> NeoPushServerTickSample(1s 滑动窗口多口径)
-> NeoGetServerTpsReport -> tools.tps()/tps_detail()」这条链路钉死，防止后续重构时
被拆断而静默退化为「恒返回 0」。

为什么需要这个检查器
------------------
TPS 计算的原始需求来自外部项目 prism-toolbox-bot（`bot-apk/bot_conn.go:529-563`
的 `handleSetTime`）。它容易被做成「假完成」——工程里**本来就有** `Packets/SetTime.h`
（协议壳）、本来就有 `TickSync` + `onIDTickSync` + 20 TPS 心跳，看名字会误以为
「TPS 已经能算了」。实际第 63 轮取证发现：`IDSetTime` **从未注册过接收回调**，
`Time` 字段全库没有第二个读取者。本检查器就是把这个取证结论固化成不变量。

高精度升级（本轮）：单间隔瞬时值把网络抖动直接当成 TPS 抖动，故算法迁移进 NeoLib：
NeoPushServerTickSample 维护 1 秒滑动窗口，产出 instant/window/ewma/min/max 五口径，
CallbackManager::onIDSetTime 只负责推入样本。本检查器的 ALGO/STORE 判据随之落在
NeoLib.cpp 的窗口实现上。

踩坑背景（项目方法论 ⑦b「有实现 ≠ 在链路上」）：上一轮（62）把解压上限的落点
判断错过一次（改在零调用点的 `ZlibHelper.h`）。所以这里的第一条不变量就是
**WIRING**：光有 `onIDSetTime` 的定义不算数，必须在注册表里真的挂上。

五条不变量
---------
  A. WIRING —— `IDSetTime` 必须在 `ClientInstance.h` 的注册表里被
     `RegisterReceiveCallBack` 挂到 `CallbackManager::onIDSetTime`；且该回调
     必须**同时**有头文件声明与 .cpp 定义（缺任一半 = LNK2001）。

  B. ZIGZAG —— `SetTime::Deserializ` 必须用 `ReadZigZag32()`。官方协议 JSON
     （tools/minecraft-data_1.21.120_protocol.json 的 packet_set_time）定义为
     `zigzag32`，而 `ReadVarInt32()` 是**纯 LEB128**，二者不互逆：服务端发
     time=1000（线上 0xd0 0x0f）用 LEB128 读回会是 2000，TPS 直接翻倍。

  C. ALGO —— 窗口实现 `NeoPushServerTickSample` 的函数体必须包含三个要素：
       ① 首包建基线（!hasBaseline 分支，不计算）—— 否则 Δ时间≈0 ⇒ 垃圾值
       ② 非正刻度增量重置（dtk<=0）—— 服务端重启/刻回绕保护
       ③ 上限 clamp（std::min(kTpsCeiling=40.0, ...)）—— 防计时毛刺，保留富余信号

  D. STORE —— 样本必须推进 NeoLib 状态（CallbackManager 调 NeoPushServerTickSample），
     该 API 必须有**声明 + 定义 + 调用**，且窗口字段 tps_window 必须在 LocalState
     里以 0.0 初始化；Python 读出口 m.def("tps") 必须存在，否则插件拿不到。

  E. FLOOR —— 扫真实文件时至少要看到这么多命中，否则判定「检查器根本没看进东西」
     （项目方法论 ⑨b：0 问题须先证明检查器真看了东西）。

用法：
    python tools/_audit_tps.py              # 扫真实源码
    python tools/_audit_tps.py --selftest   # 阳性对照（检查器本身是否有效）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

# ---- 各不变量涉及的源文件 -------------------------------------------------
CLIENT_INSTANCE_H = "Core/ClientInstance.h"
CALLBACK_H        = "Core/CallbackManager.h"
CALLBACK_CPP      = "Core/CallbackManager.cpp"
SETTIME_H         = "Packets/SetTime.h"
SETTIME_CPP       = "Packets/SetTime.cpp"
NEOLIB_H          = "Core/NeoLib.h"
NEOLIB_CPP        = "Core/NeoLib.cpp"
TOOLS_WRAPPER     = "Python/PythonToolsWrapper.cpp"

# ---- 判据正则 -------------------------------------------------------------
# A. WIRING
RE_REGISTER = re.compile(
    r"RegisterReceiveCallBack\s*\(\s*IDSetTime\s*,\s*CallbackManager::onIDSetTime\s*\)")
RE_DECL = re.compile(
    r"static\s+void\s+onIDSetTime\s*\(\s*ConnectInstance\s*\*")
RE_DEF = re.compile(
    r"void\s+CallbackManager::onIDSetTime\s*\(")

# B. ZIGZAG
RE_ZIGZAG_READ = re.compile(r"\bReadZigZag32\s*\(\s*\)")
RE_BAD_READ = re.compile(r"\bReadVarInt32\s*\(")

# C. ALGO（三要素，落在 NeoPushServerTickSample 函数体）
RE_BASELINE = re.compile(r"!\s*hasBaseline|hasBaseline")
RE_GUARD = re.compile(r"dtk\s*<=\s*0")
RE_CLAMP = re.compile(r"std::min\s*\(\s*(?:kTpsCeiling|40\.0)")

# D. STORE
RE_PUSH_DECL = re.compile(r"void\s+NeoPushServerTickSample\s*\(\s*int32_t")
RE_PUSH_DEF = re.compile(r"void\s+NeoPushServerTickSample\s*\(\s*int32_t")
RE_PUSH_CALL = re.compile(r"\bNeoPushServerTickSample\s*\(")
RE_PY_OUTLET = re.compile(r'm\.def\(\s*"tps"\s*')
RE_FIELD_INIT = re.compile(r"tps_window\s*=\s*0\.0")

# H. AVG（第 101 轮）：1 / 5 / 10 分钟长窗口平均
RE_AVG_STRUCT = re.compile(r"struct\s+NeoTpsWindowAvg\s*\{")
RE_AVG_FIELD  = re.compile(r"NeoTpsWindowAvg\s+avg_1m\s*;")
RE_AVG_SPANS  = re.compile(
    r"kTpsAvgSpanSec\s*\[[^\]]*\]\s*=\s*\{\s*60\.0\s*,\s*300\.0\s*,\s*600\.0\s*\}")
RE_AVG_FILL   = re.compile(r"out\.avg_1m\s*=\s*g_tps\.avg\[0\]")
RE_AVG_MS     = re.compile(
    r"out\.mspt\s*=\s*\(\s*tps\s*>\s*0\.0\s*\)\s*\?\s*\(\s*1000\.0\s*/\s*tps\s*\)")
RE_AVG_PY_TPS = re.compile(r'd\[\s*"avg_1m"\s*\]\s*=')
RE_AVG_PY_MS  = re.compile(r'd\[\s*"server_ms_avg_1m"\s*\]\s*=')

# 地板值
FLOOR = {
    "register": 1,   # 注册行
    "zigzag": 1,     # ReadZigZag32
    "algo": 3,       # 三要素
    "store": 4,      # 声明/定义/调用/Python 出口
    "avg": 7,        # 长窗口平均七要素
}


def strip_line_comments(src):
    """逐行去掉 // 之后的内容。行号保持不变。

    ⚠ 必须做：本工程大量**承重注释**里写着示例代码（含 ReadVarInt32 等反例），
      不去注释会把注释本身报成缺陷（假阳性）。
    """
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return out


_OVERRIDE = {}   # 仅供 --selftest-avg 用：内存覆盖，不触碰磁盘


def read(rel):
    if rel in _OVERRIDE:
        return _OVERRIDE[rel]
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8",
                       errors="replace").read()
    except OSError:
        return None


def find_function_source(name, lines):
    """按名字取函数体源码（花括号配平）。返回 str 或 None。"""
    sig = re.compile(r"^\s*[\w:<>\*&\s]*?\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{?\s*$")
    i = 0
    n = len(lines)
    last = None
    while i < n:
        if not sig.match(lines[i]):
            i += 1
            continue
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
            last = "\n".join(lines[i:min(j + 1, n)])
            i = j + 1
        else:
            i += 1
    return last


class Report(object):
    def __init__(self, real):
        self.rows = []
        self.real = real

    def check(self, ok, name, detail=""):
        self.rows.append((bool(ok), name, detail))
        return bool(ok)

    def dump(self, title):
        lines = ["--- %s ---" % title]
        n_fail = 0
        for ok, name, detail in self.rows:
            tag = "PASS" if ok else "FAIL"
            if not ok:
                n_fail += 1
            lines.append("[%s] %s%s" % (tag, name, ("  " + detail) if detail else ""))
        lines.append("--- %s：FAILED=%d / TOTAL=%d ---" % (title, n_fail, len(self.rows)))
        return "\n".join(lines), n_fail


# ---------------------------------------------------------------------------
# 不变量 A：WIRING
# ---------------------------------------------------------------------------
def check_wiring(rep):
    ci = read(CLIENT_INSTANCE_H)
    cbh = read(CALLBACK_H)
    cbc = read(CALLBACK_CPP)
    if ci is None or cbh is None or cbc is None:
        rep.check(False, "A.WIRING", "源文件缺失（ClientInstance.h / CallbackManager.h/.cpp）")
        return 0
    ci_c = "\n".join(strip_line_comments(ci))
    cbh_c = "\n".join(strip_line_comments(cbh))
    cbc_c = "\n".join(strip_line_comments(cbc))

    n = 0
    m = RE_REGISTER.search(ci_c)
    if m:
        n += 1
    rep.check(bool(m), "A.WIRING/REGISTER",
              "ClientInstance.h 注册表必须有 RegisterReceiveCallBack(IDSetTime, "
              "CallbackManager::onIDSetTime)")
    d = RE_DECL.search(cbh_c)
    rep.check(bool(d), "A.WIRING/DECL",
              "CallbackManager.h 须有 static void onIDSetTime(ConnectInstance*, ...) 声明")
    for fm in RE_DEF.finditer(cbc_c):
        n += 1
    rep.check(bool(RE_DEF.search(cbc_c)), "A.WIRING/DEF",
              "CallbackManager.cpp 须有 onIDSetTime 的定义（缺 = LNK2001）")
    return n


# ---------------------------------------------------------------------------
# 不变量 B：ZIGZAG
# ---------------------------------------------------------------------------
def check_zigzag(rep):
    src = read(SETTIME_CPP) or ""
    hdr = read(SETTIME_H) or ""
    body = find_function_source("Deserializ", strip_line_comments(src))
    n = 0
    if body is None:
        rep.check(False, "B.ZIGZAG/BODY", "SetTime.cpp 里找不到 Deserializ 定义")
        return 0
    ok = bool(RE_ZIGZAG_READ.search(body))
    if ok:
        n += 1
    rep.check(ok, "B.ZIGZAG/READ",
              "SetTime::Deserializ 必须用 ReadZigZag32()（协议字段是 zigzag32，"
              "ReadVarInt32 是纯 LEB128，读回会翻倍）")
    bad = RE_BAD_READ.search(body)
    rep.check(not bad, "B.ZIGZAG/NO_LEB",
              "SetTime::Deserializ 不得用 ReadVarInt32()（纯 LEB128，与 zigzag 不互逆）")
    # 头文件须声明 Deserializ（否则 .cpp 的 override 落空）
    ok_h = "Deserializ" in "\n".join(strip_line_comments(hdr))
    rep.check(ok_h, "B.ZIGZAG/HDR_DECL", "SetTime.h 须声明 Deserializ override")
    return n


# ---------------------------------------------------------------------------
# 不变量 C：ALGO
# ---------------------------------------------------------------------------
def check_algo(rep):
    src = read(NEOLIB_CPP) or ""
    body = find_function_source("NeoPushServerTickSample", strip_line_comments(src))
    if body is None:
        rep.check(False, "C.ALGO/BODY", "NeoLib.cpp 里找不到 NeoPushServerTickSample 定义")
        return 0
    n = 0
    for label, rx, why in [
        ("C.ALGO/BASELINE", RE_BASELINE,
         "须有「首包建基线」!hasBaseline（否则 Δ时间≈0 ⇒ 垃圾值）"),
        ("C.ALGO/GUARD", RE_GUARD,
         "须对非正刻度增量 dtk<=0 重置（服务端重启、刻回绕）"),
        ("C.ALGO/CLAMP", RE_CLAMP,
         "须 clamp 到 kTpsCeiling(40)（std::min 防计时毛刺；钳 20 会抹掉富余信号）"),
    ]:
        ok = bool(rx.search(body))
        if ok:
            n += 1
        rep.check(ok, label, why)
    return n


# ---------------------------------------------------------------------------
# 不变量 D：STORE
# ---------------------------------------------------------------------------
def check_store(rep):
    nl_h = read(NEOLIB_H) or ""
    nl_c = read(NEOLIB_CPP) or ""
    cb_c = read(CALLBACK_CPP) or ""
    tw = read(TOOLS_WRAPPER) or ""
    n = 0
    for label, src, rx, why in [
        ("D.STORE/DECL", nl_h, RE_PUSH_DECL,
         "NeoLib.h 须声明 NeoPushServerTickSample(int32_t)"),
        ("D.STORE/DEF", nl_c, RE_PUSH_DEF,
         "NeoLib.cpp 须定义 NeoPushServerTickSample(int32_t)"),
        ("D.STORE/CALL", "\n".join(strip_line_comments(cb_c)), RE_PUSH_CALL,
         "onIDSetTime 须调用 NeoPushServerTickSample(st.Time) 把样本推进状态存储"),
        ("D.STORE/PY_OUTLET", tw, RE_PY_OUTLET,
         "PythonToolsWrapper.cpp 须有 m.def(\"tps\", ...) 读出口（否则插件拿不到）"),
        ("D.STORE/FIELD_INIT", nl_c, RE_FIELD_INIT,
         "LocalState::tps_window 须以 0.0 初始化（POD 语义与零值一致）"),
    ]:
        ok = bool(rx.search(src))
        if ok:
            n += 1
        rep.check(ok, label, why)
    return n


# ---------------------------------------------------------------------------
# 不变量 H：AVG（第 101 轮）—— 1 / 5 / 10 分钟长窗口平均
#
# 失效模式（与 A/D 同类）：结构体加了字段但 NeoGetServerTpsReport 不填、
# 或 Python 出口不读 ⇒ 「有实现但拿不到」；或 MSPT 平均不取倒数关系 ⇒ 数值自相矛盾。
# ---------------------------------------------------------------------------
def check_avg(rep):
    nl_h = read(NEOLIB_H) or ""
    nl_c = read(NEOLIB_CPP) or ""
    tw = read(TOOLS_WRAPPER) or ""
    nl_c_code = "\n".join(strip_line_comments(nl_c))
    n = 0
    for label, src, rx, why in [
        ("H.AVG/STRUCT", nl_h, RE_AVG_STRUCT,
         "NeoLib.h 须声明 struct NeoTpsWindowAvg（ready/tps/mspt）"),
        ("H.AVG/FIELD", nl_h, RE_AVG_FIELD,
         "NeoServerTpsReport 须含 avg_1m 字段（1/5/10 分钟平均）"),
        ("H.AVG/SPANS", nl_c_code, RE_AVG_SPANS,
         "NeoLib.cpp 须定义 kTpsAvgSpanSec = {60.0, 300.0, 600.0}"),
        ("H.AVG/FILL", nl_c_code, RE_AVG_FILL,
         "NeoGetServerTpsReport 须把 g_tps.avg[0] 填进 out.avg_1m"),
        ("H.AVG/MSPT", nl_c_code, RE_AVG_MS,
         "长窗口 MSPT 须 = 1000 / 平均 TPS（且有 tps>0 守卫）"),
        ("H.AVG/PY_TPS", tw, RE_AVG_PY_TPS,
         "tps_detail() 须输出 avg_1m（长窗口平均 TPS）"),
        ("H.AVG/PY_MS", tw, RE_AVG_PY_MS,
         "mspt() 须输出 server_ms_avg_1m（长窗口平均 MSPT）"),
    ]:
        ok = bool(rx.search(src))
        if ok:
            n += 1
        rep.check(ok, label, why)
    return n


# ---------------------------------------------------------------------------
# 真实源码扫描 / 自检
# ---------------------------------------------------------------------------
def run_real():
    rep = Report(real=True)
    n_reg = check_wiring(rep)
    n_zz = check_zigzag(rep)
    n_algo = check_algo(rep)
    n_store = check_store(rep)
    n_avg = check_avg(rep)

    text, n_fail = rep.dump("TPS 链路审计（真实源码）")
    print(text)
    # E. FLOOR：证明检查器真看进了东西
    counts = {"register": n_reg, "zigzag": n_zz, "algo": n_algo,
              "store": n_store, "avg": n_avg}
    short = [k for k, v in FLOOR.items() if counts[k] < v]
    if short:
        print("--- E.FLOOR：FAIL —— 命中数低于地板值 %r，检查器可能没看进源码 ---"
              % (short,))
        n_fail += 1
    else:
        print("--- E.FLOOR：PASS —— 命中数 %r 均达地板值 ---" % (counts,))
    return 1 if n_fail else 0


def run_selftest():
    """阳性对照：构造 3 个「正当形态」与 3 个「缺陷形态」，确认检查器能分辨。"""
    cases = []

    # ---- 正当形态（期望：对应不变量全 PASS）----
    good_ci = "m_connection->RegisterReceiveCallBack(IDSetTime, CallbackManager::onIDSetTime);"
    cases.append(("good/wiring",
                  [("Core/ClientInstance.h", good_ci)]))

    good_zz = ("void SetTime::Deserializ(const std::vector<unsigned char>& pack) {\n"
               "    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);\n"
               "    Time = static_cast<int32_t>(br.ReadZigZag32());\n"
               "}\n")
    cases.append(("good/zigzag", [("Packets/SetTime.cpp", good_zz)]))

    good_algo = (
        "void NeoPushServerTickSample(int32_t server_tick) {\n"
        "    static bool hasBaseline = false;\n"
        "    if (!hasBaseline) { hasBaseline = true; return; }\n"
        "    if (dtk <= 0) return;\n"
        "    double window = std::min(kTpsCeiling, ticks / span);\n"
        "}\n")
    cases.append(("good/algo", [("Core/NeoLib.cpp", good_algo)]))

    # ---- 缺陷形态（期望：对应不变量 FAIL）----
    bad_zz = ("void SetTime::Deserializ(const std::vector<unsigned char>& pack) {\n"
              "    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);\n"
              "    Time = static_cast<int32_t>(br.ReadVarInt32());\n"
              "}\n")
    cases.append(("bad/lel128", [("Packets/SetTime.cpp", bad_zz)]))

    bad_algo = (
        "void NeoPushServerTickSample(int32_t server_tick) {\n"
        "    double window = static_cast<double>(server_tick);\n"
        "}\n")
    cases.append(("bad/no-baseline-no-guard-no-clamp",
                  [("Core/NeoLib.cpp", bad_algo)]))

    bad_wiring = "// RegisterReceiveCallBack(IDSetTime, ...) 被注释掉了"
    cases.append(("bad/wiring-commented", [("Core/ClientInstance.h", bad_wiring)]))

    print("--- 阳性对照（good 期望全 PASS / bad 期望有 FAIL）---")
    ok_all = True
    for name, files in cases:
        saved = {}
        for rel, content in files:
            full = os.path.join(APP, rel)
            try:
                with io.open(full, encoding="utf-8", errors="replace") as f:
                    saved[rel] = f.read()
            except OSError:
                saved[rel] = None
            with io.open(full, "w", encoding="utf-8", newline="") as f:
                f.write(content)
        try:
            rep = Report(real=False)
            if name.startswith("good/wiring") or name.startswith("bad/wiring"):
                check_wiring(rep)
            elif "zigzag" in name or "lel128" in name:
                check_zigzag(rep)
            else:
                check_algo(rep)
            text, n_fail = rep.dump(name)
            print(text)
            expect_fail = name.startswith("bad/")
            got_fail = n_fail > 0
            verdict = "OK" if (expect_fail == got_fail) else "MISMATCH"
            if verdict != "OK":
                ok_all = False
            print("=== %s -> %s（期望 %s，实际 %s）" %
                  (name, verdict, "FAIL" if expect_fail else "PASS",
                   "FAIL" if got_fail else "PASS"))
        finally:
            for rel, content in files:
                full = os.path.join(APP, rel)
                if saved[rel] is None:
                    try:
                        os.remove(full)
                    except OSError:
                        pass
                else:
                    with io.open(full, "w", encoding="utf-8", newline="") as f:
                        f.write(saved[rel])
    print("--- 自检结论：%s ---" % ("全部一致" if ok_all else "存在不一致（检查器有缺陷）"))
    return 0 if ok_all else 1


# ---------------------------------------------------------------------------
# 不变量 H 的阳性对照（--selftest-avg）
# 用**内存覆盖**（不触碰磁盘）：先给一份「七要素齐备」的合成源，确认全 PASS；
# 再逐个拆掉要素，确认恰好对应那一条转 FAIL（第 96 轮：每条判据要有独立检测力）。
# ---------------------------------------------------------------------------
_GOOD_H = (
    "struct NeoTpsWindowAvg {\n"
    "    bool   ready;\n"
    "    double tps;\n"
    "    double mspt;\n"
    "};\n"
    "struct NeoServerTpsReport {\n"
    "    NeoTpsWindowAvg avg_1m;\n"
    "    NeoTpsWindowAvg avg_5m;\n"
    "    NeoTpsWindowAvg avg_10m;\n"
    "};\n")

_GOOD_CPP = (
    "constexpr double kTpsAvgSpanSec[kTpsAvgCount] = { 60.0, 300.0, 600.0 };\n"
    "void NeoGetServerTpsReport(NeoServerTpsReport& out) {\n"
    "    out.avg_1m  = g_tps.avg[0];\n"
    "    out.avg_5m  = g_tps.avg[1];\n"
    "    out.avg_10m = g_tps.avg[2];\n"
    "}\n"
    "void compute() {\n"
    "    out.mspt  = (tps > 0.0) ? (1000.0 / tps) : -1.0;\n"
    "}\n")

_GOOD_TOOLS = (
    '              d["avg_1m"]        = r1(r.avg_1m.tps);\n'
    '              d["server_ms_avg_1m"]  = r2(r.avg_1m.ready  ? r.avg_1m.mspt  : -1.0);\n')


def run_selftest_avg():
    global _OVERRIDE
    base = {NEOLIB_H: _GOOD_H, NEOLIB_CPP: _GOOD_CPP, TOOLS_WRAPPER: _GOOD_TOOLS}

    cases = [
        ("good/七要素齐备", None, None, None, False),
        ("bad/缺 struct", NEOLIB_H,
         "struct NeoTpsWindowAvg {", "/* removed */", True),
        ("bad/缺 avg_1m 字段", NEOLIB_H,
         "NeoTpsWindowAvg avg_1m;", "/* removed */", True),
        ("bad/缺 kTpsAvgSpanSec", NEOLIB_CPP,
         "kTpsAvgSpanSec[kTpsAvgCount] = { 60.0, 300.0, 600.0 }",
         "kTpsAvgSpanSec[kTpsAvgCount] = { 60.0 }", True),
        ("bad/报告不填 avg_1m", NEOLIB_CPP,
         "out.avg_1m  = g_tps.avg[0];", "/* removed */", True),
        ("bad/MSPT 非倒数关系", NEOLIB_CPP,
         "out.mspt  = (tps > 0.0) ? (1000.0 / tps) : -1.0;",
         "out.mspt  = tps;", True),
        ("bad/缺 tps_detail 出口", TOOLS_WRAPPER,
         'd["avg_1m"]        = r1(r.avg_1m.tps);', "/* removed */", True),
        ("bad/缺 mspt 出口", TOOLS_WRAPPER,
         'd["server_ms_avg_1m"]', 'd["server_ms_avg_X"]', True),
    ]

    print("--- H.AVG 阳性对照（内存覆盖，不写磁盘）---")
    ok_all = True
    for name, rel, needle, repl, want_fail in cases:
        _OVERRIDE = dict(base)
        if rel is not None:
            src = _OVERRIDE[rel]
            hits = src.count(needle)
            if hits != 1:
                print("  !! %-24s 变异串唯一性守卫失败（命中 %d 次）" % (name, hits))
                ok_all = False
                continue
            _OVERRIDE[rel] = src.replace(needle, repl)
        rep = Report(real=False)
        check_avg(rep)
        text, n_fail = rep.dump(name)
        print(text)
        got_fail = n_fail > 0
        verdict = "OK" if (want_fail == got_fail) else "MISMATCH"
        if verdict != "OK":
            ok_all = False
        print("=== %s -> %s（期望 %s，实际 %s）" %
              (name, verdict, "FAIL" if want_fail else "PASS",
               "FAIL" if got_fail else "PASS"))
    _OVERRIDE = {}
    print("--- 自检结论：%s ---" % ("全部一致" if ok_all else "存在不一致（检查器有缺陷）"))
    return 0 if ok_all else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(run_selftest())
    if "--selftest-avg" in sys.argv:
        sys.exit(run_selftest_avg())
    sys.exit(run_real())
