# -*- coding: utf-8 -*-
"""飞行 / 移动输入层（tools 的 [fly] 域）审计：默认零影响、位号与协议表逐项一致、
镜像位默认不发、新函数不欠定义。

为什么需要这个检查器
------------------
第 60 轮把 prism-toolbox-bot 的 Fly API 落成 C++：把飞行位 / MoveVector / 朝向 /
起降手势**叠加到既有的 50ms 心跳 PlayerAuthInput** 上。这里的风险与其它模块不同：

  ① 它改的是**出站包**。改错一个输入位不会报错，服务端会把**另一个有意义的标志**
     当真 —— 属于静默改变输入语义，只能靠静态判据兜住。
  ② 默认配置下这条心跳本来是**不跑**的（ClientInstance::BaseTick 只在
     m_source_auth_input 为真时调 TickHandles，而它只由 --auto_auth_input 置位）。
     ⇒ 新代码必须有「总开关默认关」的不变量，否则升级本版本就等于改所有人的行为。
  ③ 输入位的位号有**两套口径**：官方 1.21.120 协议表
     （tools/minecraft-data_1.21.120_protocol.json）与网易 / FFM / pre-transfer
     变体表从第 45 位起相差 1。凡是不能逐项对齐的位，一律不许出现在本层。
  ④ `cl /Zs` 查不出 LNK2001（本机手工拼 INCLUDE 做过语法检查，只能靠这里补自查）。

本检查器把六段不变量钉死：

  A. OFF       —— applyFlyInput() 的每个调用点都必须被 Params::fly_enabled 门控
                  （同一行或紧邻上一行）。关掉时这条路径根本不存在。
  B. BITS      —— fly 区段里出现的每个 PlayerAuthInputData **枚举名**，其枚举索引处的
                  协议表位名必须**恰好等于**该枚举名的小写形式。
                  判据完全从语料派生（枚举顺序 x 协议 JSON），不含任何手写位号：
                  对不上就说明枚举与目标服务端的表错位（例如把 START_FLYING 塞到 43，
                  发出去服务端收到的是 stop_flying）。
  C. RAW       —— 起降手势里的 `*_raw` 镜像位：FlyRawIndex 的每个常量必须**显式初始化**
                  且值落在协议派生的 [hotbar_only_touch, sneak_current_raw+1] 区间内；
                  每个 flyRawBit() 调用的第一个实参必须是 Params::fly_raw_flags_mode；
                  该开关的初始值必须是 0（默认不发 —— 两套口径未定，宁可少发）。
  D. ENUMCOVER —— enum PlayerAuthInputData 至少要枚举到协议表里 received_server_data
                  的索引。少了就连 start_flying / stop_flying 都取不到名字。
  E. NOWIRE    —— fly 层自己不许碰线格式：区段内不得出现 bw. / .Serializ( / WriteVar /
                  WriteFloat / WriteBool / WriteVec（本层只允许改字段取值）。
  F. DEFS      —— fly 区段里调用的每个本工程函数都必须在某个 .cpp 里有顶层定义；
                  每个 `->FlyXxx(` 成员调用必须在 Core/LocalPlayer.h 里有定义体。
                  （= `cl /Zs` 查不出 LNK2001 的补偿）
  G. BITWIDTH  —— PlayerAuthInput::Serializ() 里位集合的线格式必须是
                  「无符号 64 位基底的移位」+「WriteVarUInt64 写整个字」。
                  协议表把 InputFlag 标成 varint128 共 65 位，而 <2^64 的值的 LEB128
                  编码与 128 位版本逐字节相同，所以 64 位字是对的；但位号必须 ≤63，
                  否则 `1ULL << 64` 是未定义行为（该位根本发不出去）。

用法：
    python tools/_audit_fly.py              # 扫真实源码（明细 -> tools/_fly_report.txt）
    python tools/_audit_fly.py --selftest   # 阳性对照（明细 -> tools/_fly_selftest.txt）
退出码：0 = 无 FAIL；1 = 有 FAIL
"""

import io
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

PROTO_JSON = os.path.join(ROOT, "tools", "minecraft-data_1.21.120_protocol.json")

ENUM_HEADER = "Packets/PlayerAuthInput.h"
CALLBACK = "Core/CallbackManager.cpp"
TOOLSWRAP = "Python/PythonToolsWrapper.cpp"
PARAMS_H = "Core/StartupParams.h"
PARAMS_CPP = "Core/StartupParams.cpp"
LOCALPLAYER_H = "Core/LocalPlayer.h"

# ---- 地板值：真实源码扫描时至少要看到这么多命中，否则判定「检查器空转」 ----
DEFAULT_FLOORS = {
    "gate": 1,      # applyFlyInput 的门控调用点
    "bits": 12,     # 解析出的输入位引用条数（实测 23）
    "enum": 45,     # enum PlayerAuthInputData 条目数下限
    "raw": 6,       # FlyRawIndex 常量条数
    "defs": 2,      # fly 区段里解析出的「本工程函数」调用名条数（实测 2：
                    # GetClientIsFlying / GetClientDimension；成员方法由 F2 单独覆盖）
}

# 区段锚点（用标识符/枚举名定位，不写行号）
ANCHOR_CM_BEGIN = "enum FlyRawIndex"
ANCHOR_CM_END = "void CallbackManager::runLoopAuthInput"
ANCHOR_WRAP_BEGIN = "LocalPlayer* flyLocalPlayer()"

# 不参与「函数是否存在」检查的 C++ 关键字
NOT_A_CALL = {
    "if", "for", "while", "switch", "return", "sizeof", "decltype", "alignof",
    "static_cast", "reinterpret_cast", "const_cast", "dynamic_cast", "new", "delete",
    "throw", "catch", "operator", "typedef", "using", "struct", "class", "enum",
}
# 下划线分隔的全大写标识符 = 宏（PYBIND11_MODULE 之类），不是函数
RE_MACRO = re.compile(r"^[A-Z][A-Z0-9_]*$")


# --------------------------------------------------------------------------
#  文本预处理
# --------------------------------------------------------------------------
def read(path):
    try:
        return io.open(path, encoding="utf-8", errors="replace").read()
    except Exception:
        return ""


def strip_code(src):
    """去掉注释与字符串字面量，**保留换行数**（行号因此可直接用 count('\\n') 还原）。

    ⚠ 必须去字符串：fly 的 docstring 里就写着 ``START_FLYING(42)`` / ``jump_down``
      这类反例，不去掉会把文档当成代码报缺陷。
    """
    src = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    src = re.sub(r'"(?:\\.|[^"\\\n])*"', '""', src)
    return src


def line_of(text, idx):
    return text[:idx].count("\n") + 1


def is_definition(text, lparen):
    """text[lparen] == '(' -> 该 '(' 属于一个**函数定义头**吗（配对的右括号后紧跟 '{'）。

    用来把人名函数定义头（`static void applyFlyInput(...) {`）与调用点区分开 ——
    否则「找调用点」和「查 flyRawBit 实参」都会把自己的定义头当成一处用法。
    """
    depth, i = 0, lparen
    while i < len(text):
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                j = i + 1
                while j < len(text) and text[j] in " \t\r\n":
                    j += 1
                return j < len(text) and text[j] == "{"
        i += 1
    return False


# --------------------------------------------------------------------------
#  语料派生：协议表的输入位清单
# --------------------------------------------------------------------------
def load_input_flags(path=PROTO_JSON):
    """协议 JSON 的 InputFlag.flags -> (names, index_of)。

    这是检查器**唯一的位号来源**：它自己不写任何位号字面量。
    """
    d = json.loads(io.open(path, encoding="utf-8").read())
    spec = d["types"]["InputFlag"]
    node = spec[1] if isinstance(spec, list) else spec
    names = list(node["flags"])
    return names, {n: i for i, n in enumerate(names)}


# --------------------------------------------------------------------------
#  解析：enum PlayerAuthInputData 的「名字 -> 索引」
# --------------------------------------------------------------------------
RE_ENUM = re.compile(r"enum\s+PlayerAuthInputData\s*\{(.*?)\}", re.S)
RE_RAW_ENUM = re.compile(r"enum\s+FlyRawIndex\s*\{(.*?)\}", re.S)


def parse_named_enum(src, regex):
    m = regex.search(strip_code(src))
    if not m:
        return [], []
    items = []
    for item in m.group(1).split(","):
        t = item.strip()
        if not t:
            continue
        mm = re.match(r"([A-Za-z_]\w*)\s*(?:=\s*(-?\d+))?$", t)
        if mm:
            items.append((mm.group(1), int(mm.group(2)) if mm.group(2) else None))
    names = [n for n, _ in items]
    return names, items


# --------------------------------------------------------------------------
#  判据
# --------------------------------------------------------------------------
def check(sources, flags_names, flags_index, cpp_defs, floors=None):
    """sources: {相对路径: 原始源码} -> (findings, stats)

    findings: [(level, rel, line_no, msg)]，level ∈ {'FAIL','OK'}
    """
    fl = dict(DEFAULT_FLOORS)
    if floors:
        fl.update(floors)

    findings = []

    def add(level, rel, line, msg):
        findings.append((level, rel, line, msg))

    # 预处理 + 区段定位
    code = {r: strip_code(t) for r, t in sources.items()}
    meta = {}
    for rel, begin, end in ((CALLBACK, ANCHOR_CM_BEGIN, ANCHOR_CM_END),
                            (TOOLSWRAP, ANCHOR_WRAP_BEGIN, None)):
        text = code.get(rel, "")
        a = text.find(begin)
        b = text.find(end, a) if (a >= 0 and end) else -1
        if a < 0 or (end and b < 0):
            meta[rel] = None
            add("FAIL", rel, 0,
                "找不到 fly 区段（锚点 %r .. %r）—— 锚点已腐烂，检查器不可信" % (begin, end))
        else:
            meta[rel] = (a, b if b >= 0 else len(text))

    def in_region(rel, idx):
        m = meta.get(rel)
        return bool(m) and m[0] <= idx < m[1]

    enum_names, enum_items = parse_named_enum(sources.get(ENUM_HEADER, ""), RE_ENUM)
    enum_index = {n: i for i, (n, _) in enumerate(enum_items)}

    # ---------------- A. OFF：总开关必须门控每个调用点 ----------------
    cb_code = code.get(CALLBACK, "")
    gate_hits = 0
    for m in re.finditer(r"\bapplyFlyInput\s*\(", cb_code):
        lparen = cb_code.index("(", m.start())
        if is_definition(cb_code, lparen):
            continue                        # 函数定义头，不是调用点
        gate_hits += 1
        line_start = cb_code.rfind("\n", 0, m.start()) + 1
        line_end = cb_code.find("\n", m.start())
        line = cb_code[line_start:line_end if line_end >= 0 else len(cb_code)]
        prev_start = cb_code.rfind("\n", 0, max(line_start - 1, 0)) + 1
        prev = cb_code[prev_start:line_start - 1] if line_start > 0 else ""
        ln = line_of(cb_code, m.start())
        if "Params::fly_enabled" in line or "Params::fly_enabled" in prev:
            add("OK", CALLBACK, ln, "applyFlyInput 调用点已由 Params::fly_enabled 门控")
        else:
            add("FAIL", CALLBACK, ln,
                "applyFlyInput 调用点未被 Params::fly_enabled 门控 —— 总开关失效，"
                "默认配置下会改动所有人的出站包")
    if gate_hits < fl["gate"]:
        add("FAIL", CALLBACK, 0,
            "地板值未达标：applyFlyInput 调用点只找到 %d 处（下限 %d）—— 检查器可能没看进东西"
            % (gate_hits, fl["gate"]))

    # ---------------- B. BITS：枚举名 <-> 协议表 逐项一致 ----------------
    bit_hits = 0
    for rel in (CALLBACK, TOOLSWRAP):
        text = code.get(rel, "")
        for m in re.finditer(r"(?<![\w.])([A-Z][A-Z0-9_]+)\b", text):
            if not in_region(rel, m.start()):
                continue
            name = m.group(1)
            if name not in enum_index:
                continue
            bit_hits += 1
            idx = enum_index[name]
            ln = line_of(text, m.start())
            if idx >= len(flags_names):
                add("FAIL", rel, ln,
                    "位名 %s 解析到索引 %d，超出协议表长度 %d —— 该位在官方 1.21.120 里不存在"
                    % (name, idx, len(flags_names)))
            elif flags_names[idx] == name.lower():
                add("OK", rel, ln, "位名 %s -> 索引 %d -> 协议表 %s（一致）"
                    % (name, idx, flags_names[idx]))
            else:
                add("FAIL", rel, ln,
                    "位名 %s 解析到索引 %d，协议表该处是 %s（不是 %s）—— 枚举与目标服务端的表"
                    "错位，发出去会变成另一个有意义的标志" % (name, idx, flags_names[idx], name.lower()))
    if bit_hits < fl["bits"]:
        add("FAIL", "", 0,
            "地板值未达标：fly 区段只解析出 %d 条输入位引用（下限 %d）" % (bit_hits, fl["bits"]))

    # ---------------- C. RAW：镜像位默认不发 ----------------
    raw_cb = code.get(CALLBACK, "")
    _, raw_items = parse_named_enum(raw_cb, RE_RAW_ENUM)
    if len(raw_items) < fl["raw"]:
        add("FAIL", CALLBACK, 0,
            "地板值未达标：FlyRawIndex 只解析出 %d 个常量（下限 %d）" % (len(raw_items), fl["raw"]))
    lo = flags_index.get("hotbar_only_touch")
    hi = flags_index.get("sneak_current_raw")
    if lo is None or hi is None:
        add("FAIL", CALLBACK, 0, "协议表里找不到 hotbar_only_touch / sneak_current_raw —— 判据来源失效")
    else:
        for name, val in raw_items:
            if val is None:
                add("FAIL", CALLBACK, 0,
                    "FlyRawIndex::%s 未显式初始化 —— 隐式递增会在中间插入常量时静默改号" % name)
            elif not (lo <= val <= hi + 1):
                add("FAIL", CALLBACK, 0,
                    "FlyRawIndex::%s = %d 落在协议派生的合法区间 [%d, %d] 之外（两套口径的 raw 位"
                    "都在这个区间里）" % (name, val, lo, hi + 1))
            else:
                add("OK", CALLBACK, 0, "FlyRawIndex::%s = %d（区间 [%d, %d] 内）"
                    % (name, val, lo, hi + 1))

    n_raw_call = 0
    for m in re.finditer(r"\bflyRawBit\s*\(", raw_cb):
        if not in_region(CALLBACK, m.start()):
            continue
        lparen = raw_cb.index("(", m.start())
        if is_definition(raw_cb, lparen):
            continue                        # 定义头 `static int flyRawBit(int mode, ...)`
        tail = raw_cb[lparen + 1:lparen + 200]
        mm = re.match(r"\s*([^,()]+?)\s*,", tail)
        if not mm:
            continue
        n_raw_call += 1
        arg = mm.group(1).strip()
        if arg == "Params::fly_raw_flags_mode":
            add("OK", CALLBACK, line_of(raw_cb, m.start()),
                "flyRawBit 调用已由 Params::fly_raw_flags_mode 选择口径")
        else:
            add("FAIL", CALLBACK, line_of(raw_cb, m.start()),
                "flyRawBit 的第一个实参是 %r（应为 Params::fly_raw_flags_mode）—— "
                "镜像位口径必须由运行时开关决定，不能写死" % arg)
    if n_raw_call < 1:
        add("FAIL", CALLBACK, 0, "没有任何 flyRawBit 调用 —— 检查器与实现已经脱节")

    for rel in (PARAMS_CPP, CALLBACK):
        src = code.get(rel, "")
        for m in re.finditer(r"fly_raw_flags_mode\s*=\s*(-?\d+)\s*;", src):
            v = int(m.group(1))
            if v == 0:
                add("OK", rel, line_of(src, m.start()),
                    "fly_raw_flags_mode 默认值为 0（默认不发镜像位）")
            else:
                add("FAIL", rel, line_of(src, m.start()),
                    "fly_raw_flags_mode 的初始值是 %d（必须为 0）—— 两套口径缺现场证据时"
                    "默认发镜像位等于静默改变输入语义" % v)

    # ---------------- D. ENUMCOVER ----------------
    need_idx = flags_index.get("received_server_data")
    if need_idx is None:
        add("FAIL", ENUM_HEADER, 0, "协议表里找不到 received_server_data —— 判据来源失效")
    elif len(enum_items) <= need_idx:
        add("FAIL", ENUM_HEADER, 0,
            "enum PlayerAuthInputData 只枚举了 %d 项（最后一项 %s），而协议表 received_server_data "
            "在索引 %d ⇒ start_flying/stop_flying 连名字都没有"
            % (len(enum_items), enum_names[-1] if enum_names else "<空>", need_idx))
    else:
        add("OK", ENUM_HEADER, 0,
            "enum 共 %d 项，最后一项 %s；已覆盖 received_server_data（索引 %d）"
            % (len(enum_items), enum_names[-1], need_idx))
    if len(enum_items) < fl["enum"]:
        add("FAIL", ENUM_HEADER, 0, "地板值未达标：枚举条目数 %d < %d"
            % (len(enum_items), fl["enum"]))

    # ---------------- E. NOWIRE ----------------
    wire_re = re.compile(r"\bbw\s*\.|\.Serializ\s*\(|\bWriteVar|\bWriteFloat|\bWriteBool|\bWriteVec")
    n_wire = 0
    for rel in (CALLBACK, TOOLSWRAP):
        text = code.get(rel, "")
        for m in wire_re.finditer(text):
            if not in_region(rel, m.start()):
                continue
            n_wire += 1
            add("FAIL", rel, line_of(text, m.start()),
                "fly 区段里出现线格式写入 %r —— 本层只允许改字段取值，不许自己序列化"
                % m.group(0).strip())
    if n_wire == 0:
        add("OK", CALLBACK, 0, "fly 区段未出现任何线格式写入（bw./Serializ/Write*）")

    # ---------------- F. DEFS ----------------
    called = set()
    for rel in (CALLBACK, TOOLSWRAP):
        text = code.get(rel, "")
        for m in re.finditer(r"(?<![\w.>:])([A-Z][A-Za-z0-9_]*)\s*\(", text):
            if not in_region(rel, m.start()):
                continue
            name = m.group(1)
            if name in NOT_A_CALL or RE_MACRO.match(name):
                continue
            called.add(name)
    if len(called) < fl["defs"]:
        add("FAIL", "", 0, "地板值未达标：fly 区段只解析出 %d 个函数调用名（下限 %d）"
            % (len(called), fl["defs"]))
    for name in sorted(called):
        if name in cpp_defs:
            add("OK", "", 0, "函数 %s 有顶层定义" % name)
        else:
            add("FAIL", "", 0,
                "fly 区段调用了 %s，但全工程 .cpp 里找不到它的顶层定义 —— "
                "Linux 编译会在此处报 undefined reference" % name)

    lp = code.get(LOCALPLAYER_H, "")
    members = set()
    for rel in (CALLBACK, TOOLSWRAP):
        text = code.get(rel, "")
        for m in re.finditer(r"(?:->|\.)(Fly[A-Z]\w*)\s*\(", text):
            if in_region(rel, m.start()):
                members.add(m.group(1))
    for name in sorted(members):
        if re.search(r"\b" + re.escape(name) + r"\s*\([^;{]*\)\s*(?:const\s*)?\{", lp):
            add("OK", LOCALPLAYER_H, 0, "LocalPlayer::%s 有定义体" % name)
        else:
            add("FAIL", LOCALPLAYER_H, 0,
                "fly 区段调用了 LocalPlayer::%s，但 LocalPlayer.h 里没有它的定义体 —— "
                "只声明不定义会报 undefined reference" % name)

    # ---------------- G. BITWIDTH：位集合的线格式 ----------------
    pa = code.get(ENUM_HEADER, "")
    m = re.search(r"Serializ\s*\(\s*\)\s*override\s*\{", pa)
    if not m:
        add("FAIL", ENUM_HEADER, 0, "找不到 PlayerAuthInput::Serializ() —— 判据面失效")
    else:
        body = pa[m.end():pa.find("\n    }", m.end()) if pa.find("\n    }", m.end()) > 0 else len(pa)]
        # 判据只钉「移位基底必须是无符号 64 位」，不钉右操作数的写法：
        # 真身 application/Packets/PlayerAuthInput.h:97 是 `KeyMode |= ((unsigned __int64)1 << bit);`
        # —— bit 已在 :95-96 由 `if (bit >= 0 && bit < 64)` 夹紧，所以右操作数没有 (int) 强转。
        # 旧判据把 `<< (int)` 当成必选，于是把这处**正确**实现报成「有符号移位」（假阳性）。
        # 现在右操作数允许：可选的 (int) 强转、可选 ULL 后缀、以及任意标识符。
        shift = re.search(
            r"\(\s*(unsigned\s+__int64|uint64_t)\s*\)\s*1\s*(?:ULL)?\s*<<\s*\(?\s*(?:int\s*\)\s*)?\w+",
            body)
        write = re.search(r"\bWriteVarUInt64\s*\(\s*KeyMode\s*\)", body)
        if shift:
            # 回显实测到的移位形态：只打 OK 无法与「判据根本没匹配到东西」区分。
            add("OK", ENUM_HEADER, 0,
                "位集合用无符号 64 位基底移位（实测 %r）" % shift.group(0))
        else:
            add("FAIL", ENUM_HEADER, 0,
                "位集合的移位基底不是 unsigned __int64/uint64_t —— 用有符号移位在 bit63 "
                "上是未定义行为，且高位会被符号扩展")
        if write:
            add("OK", ENUM_HEADER, 0, "位集合用 WriteVarUInt64 整体写出（LEB128，与协议表一致）")
        else:
            add("FAIL", ENUM_HEADER, 0,
                "位集合没有用 WriteVarUInt64 整体写出 —— 协议表 InputFlag 是 varint128，"
                "定点长/逐位写都会改变线格式")
        if len(enum_items) > 64:
            add("FAIL", ENUM_HEADER, 0,
                "枚举条目数 %d > 64：位号 64 落在 64 位字之外，`1ULL << 64` 是未定义行为，"
                "该位发不出去" % len(enum_items))
        else:
            add("OK", ENUM_HEADER, 0, "枚举条目数 %d ≤ 64（位号都在 64 位字的可表示范围内）"
                % len(enum_items))

    stats = {"gate": gate_hits, "bits": bit_hits, "enum": len(enum_items),
             "raw": len(raw_items), "raw_call": n_raw_call,
             "defs": len(called), "members": len(members), "wire": n_wire}
    return findings, stats


# --------------------------------------------------------------------------
#  自检样例（阳性 / 阴性对照）
# --------------------------------------------------------------------------
SELFTEST_FLAGS = [
    "ascend", "descend", "north_jump", "jump_down", "sprint_down", "change_height",
    "jumping", "auto_jumping_in_water", "sneaking", "sneak_down", "up", "down", "left",
    "right", "up_left", "up_right", "want_up", "want_down", "want_down_slow",
    "want_up_slow", "sprinting", "ascend_block", "descend_block", "sneak_toggle_down",
    "persist_sneak", "start_sprinting", "stop_sprinting", "start_sneaking",
    "stop_sneaking", "start_swimming", "stop_swimming", "start_jumping", "start_gliding",
    "stop_gliding", "item_interact", "block_action", "item_stack_request",
    "handled_teleport", "emoting", "missed_swing", "start_crawling", "stop_crawling",
    "start_flying", "stop_flying", "received_server_data", "client_predicted_vehicle",
    "paddling_left", "paddling_right", "block_breaking_delay_enabled",
    "horizontal_collision", "vertical_collision", "down_left", "down_right",
    "start_using_item", "camera_relative_movement_enabled",
    "rot_controlled_by_move_direction", "start_spin_attack", "stop_spin_attack",
    "hotbar_only_touch", "jump_released_raw", "jump_pressed_raw", "jump_current_raw",
    "sneak_released_raw", "sneak_pressed_raw", "sneak_current_raw",
]
SELFTEST_INDEX = {n: i for i, n in enumerate(SELFTEST_FLAGS)}

SELFTEST_ENUM = [
    "ASCEND", "DESCEND", "NORTH_JUMP", "JUMP_DOWN", "SPRINT_DOWN", "CHANGE_HEIGHT",
    "JUMPING", "AUTO_JUMPING_IN_WATER", "SNEAKING", "SNEAK_DOWN", "UP", "DOWN", "LEFT",
    "RIGHT", "UP_LEFT", "UP_RIGHT", "WANT_UP", "WANT_DOWN", "WANT_DOWN_SLOW",
    "WANT_UP_SLOW", "SPRINTING", "ASCEND_SCAFFOLDING", "DESCEND_SCAFFOLDING",
    "SNEAK_TOGGLE_DOWN", "PERSIST_SNEAK", "START_SPRINTING", "STOP_SPRINTING",
    "START_SNEAKING", "STOP_SNEAKING", "START_SWIMMING", "STOP_SWIMMING",
    "START_JUMPING", "START_GLIDING", "STOP_GLIDING", "PERFORM_ITEM_INTERACTION",
    "PERFORM_BLOCK_ACTIONS", "PERFORM_ITEM_STACK_REQUEST", "HANDLED_TELEPORT",
    "EMOTING", "MISSED_SWING", "START_CRAWLING", "STOP_CRAWLING", "START_FLYING",
    "STOP_FLYING", "CLIENT_ACK_SERVER_DATA",
]

SELFTEST_CB = """
enum FlyRawIndex {
    kFlyRawJumpReleased  = 60,
    kFlyRawJumpPressed   = 61,
    kFlyRawJumpCurrent   = 62,
    kFlyRawSneakReleased = 63,
    kFlyRawSneakPressed  = 64,
    kFlyRawSneakCurrent  = 65,
};
static int flyRawBit(int mode, int neteaseIndex) { return mode == 1 ? neteaseIndex : -1; }
static void applyFlyInput(PlayerAuthInput& a, LocalPlayer* lp) {
    const FlyState f = lp->FlyTickAdvance();
    if (f.holdJump) { add(WANT_UP); add(ASCEND); }
    if (f.holdSneak) { add(START_SNEAKING); add(SNEAKING); }
    if (f.gestureStep == 1) { add(JUMP_DOWN); add(JUMPING); }
    addRaw(flyRawBit(Params::fly_raw_flags_mode, kFlyRawJumpPressed));
    add(START_FLYING);
    add(STOP_FLYING);
    add(DESCEND);
    add(WANT_DOWN);
    add(UP);
    add(DOWN);
    add(LEFT);
    add(RIGHT);
}
void CallbackManager::runLoopAuthInput(ClientInstance* ctx) { }
"""

SELFTEST_WRAP = """
LocalPlayer* flyLocalPlayer() { ClientInstance* ci = g_client_instance; return ci ? ci->getLocalPlayer() : nullptr; }
void flyApplyEnabled(bool on) { Params::fly_enabled = on; }
PYBIND11_MODULE(tools, m) {
    m.def("fly_start", []() -> bool {
        lp->FlySetRequested(true);
        lp->FlyArmGesture((int)START_FLYING);
        return GetClientIsFlying() != 0;
    });
}
"""

SELFTEST_LP = (
    "void FlySetRequested(bool r) { m_fly.requested = r; }\n"
    "void FlyArmGesture(int f) { m_fly.gestureStep = 1; }\n"
    "FlyState FlyTickAdvance() { return m_fly; }\n"
)


def gate(src):
    """在 applyFlyInput 定义之前插一条**已门控**的调用。"""
    return src.replace("static void applyFlyInput(",
                       "if (Params::fly_enabled) applyFlyInput(a, lp);\n"
                       "static void applyFlyInput(", 1)


def selftest_sources(enum=None, cb=None, wrap=None, params=None, serializ=None):
    if serializ is None:
        # 健康样例的移位形态**照抄真身**（application/Packets/PlayerAuthInput.h:95-98）：
        # 位号先存成长量 bit 并被 0 <= bit < 64 夹紧，所以移位右操作数**没有 (int) 强转**。
        # 旧判据把 `<< (int)` 写死，正是这一点把真身误报成 FAIL —— 样例必须是真身形态，
        # 否则自检永远发现不了这类假阳性。
        serializ = (
            "class PlayerAuthInput {\n"
            "    std::vector<unsigned char> Serializ() override {\n"
            "        unsigned __int64 KeyMode = 0;\n"
            "        for (PlayerAuthInputData data : this->inputData) {\n"
            "            const int bit = (int)data;\n"
            "            if (bit >= 0 && bit < 64) {\n"
            "                KeyMode |= ((unsigned __int64)1 << bit);\n"
            "            }\n"
            "        }\n"
            "        bw.WriteVarUInt64(KeyMode);\n"
            "        return bw.vect();\n"
            "    }\n"
            "};\n"
        )
    return {
        ENUM_HEADER: ("enum PlayerAuthInputData {\n" + ",\n".join(enum or SELFTEST_ENUM)
                      + "\n};\n" + serializ),
        CALLBACK: cb if cb is not None else SELFTEST_CB,
        TOOLSWRAP: wrap if wrap is not None else SELFTEST_WRAP,
        PARAMS_CPP: params if params is not None else
                    "bool Params::fly_enabled = false;\nint Params::fly_raw_flags_mode = 0;\n",
        LOCALPLAYER_H: SELFTEST_LP,
    }


SELFTEST_DEFS = {"applyFlyInput", "flyRawBit", "flyLocalPlayer", "flyApplyEnabled",
                 "GetClientIsFlying"}
# 自检用的低地板：样例只有一两个函数、十个左右的位引用，用真实地板会一律报「地板未达标」，
# 那样每个负例都会「因为地板而非因为缺陷」通过 —— 阳性对照就失去意义了。
# 地板本身由「空文件」那条用例单独验证。
SELFTEST_FLOORS = {"gate": 1, "bits": 10, "enum": 45, "raw": 6, "defs": 1}


def run_selftest():
    """阳性对照：每条用例都给出**期望的 FAIL 条数**。

    want == 0   表示必须一条 FAIL 都没有（健康样例）；
    want is None 表示必须至少有 1 条 FAIL（不锁死具体条数 —— 缺陷会连带触发多条）。
    """
    cases = []

    def run(name, srcs, want, defs=None):
        fs, st = check(srcs, SELFTEST_FLAGS, SELFTEST_INDEX,
                       SELFTEST_DEFS if defs is None else defs, SELFTEST_FLOORS)
        nfail = sum(1 for lvl, _, _, _ in fs if lvl == "FAIL")
        cases.append((name, nfail, want))

    def with_cb(fn):
        """对健康样例做文本改写。"""
        return selftest_sources(cb=fn(gate(SELFTEST_CB)))

    HEALTHY = selftest_sources(cb=gate(SELFTEST_CB))

    run("健康样例：已门控 + 位名与协议表逐项一致", HEALTHY, 0)
    run("漏掉总开关（applyFlyInput 未门控）",
        selftest_sources(cb=SELFTEST_CB), None)
    run("枚举与协议表错位（去掉一项，整体前移）",
        selftest_sources(enum=[n for n in SELFTEST_ENUM if n != "HANDLED_TELEPORT"],
                         cb=gate(SELFTEST_CB)), None)
    run("用了协议表里不存在的位（raw 位硬塞进枚举）",
        selftest_sources(enum=SELFTEST_ENUM + ["JUMP_PRESSED_RAW"],
                         cb=gate(SELFTEST_CB).replace("add(START_FLYING);",
                                                      "add(JUMP_PRESSED_RAW);")), None)
    # 2 字符位名（UP）：曾因正则写成 [A-Z][A-Z0-9_]{2,} 而被整段漏掉。这里把 UP 与 DOWN
    # 的声明位置对调（长度不变、其它名字的索引不变），并让样例里只剩 UP 一个 2 字符引用 ——
    # 若正则又漏掉它，本条就会「0 FAIL」而暴露出来。
    swapped = list(SELFTEST_ENUM)
    iu, idn = swapped.index("UP"), swapped.index("DOWN")
    swapped[iu], swapped[idn] = swapped[idn], swapped[iu]
    run("2 字符位名 UP 必须被解析（漏解析则本条不报错）",
        selftest_sources(enum=swapped,
                         cb=gate(SELFTEST_CB).replace("add(DOWN);", "")), None)
    run("镜像位口径写死（不是 Params::fly_raw_flags_mode）",
        with_cb(lambda s: s.replace("flyRawBit(Params::fly_raw_flags_mode,",
                                    "flyRawBit(1,")), None)
    run("镜像位默认值被改成 1（默认发镜像位）",
        selftest_sources(cb=gate(SELFTEST_CB),
                         params="int Params::fly_raw_flags_mode = 1;\n"), None)
    run("镜像位常量未显式初始化（隐式递增会静默改号）",
        with_cb(lambda s: s.replace("kFlyRawJumpPressed   = 61,", "kFlyRawJumpPressed,")), None)
    run("镜像位常量落在合法区间之外",
        with_cb(lambda s: s.replace("kFlyRawJumpPressed   = 61,", "kFlyRawJumpPressed   = 6,")), None)
    run("枚举没覆盖到 received_server_data",
        selftest_sources(enum=SELFTEST_ENUM[:37], cb=gate(SELFTEST_CB)), None)
    run("fly 层自己写线格式（bw.WriteVarUInt64）",
        with_cb(lambda s: s.replace("add(START_FLYING);",
                                    "bw.WriteVarUInt64(1); add(START_FLYING);")), None)
    run("位集合改用定长写（WriteUInt64，线格式与 varint128 不符）",
        selftest_sources(cb=gate(SELFTEST_CB),
                         serializ=("class PlayerAuthInput {\n"
                                   "    std::vector<unsigned char> Serializ() override {\n"
                                   "        unsigned __int64 KeyMode = 0;\n"
                                   "        KeyMode |= ((unsigned __int64)1 << (int)data);\n"
                                   "        bw.WriteUInt64(KeyMode);\n"
                                   "        return bw.vect();\n"
                                   "    }\n"
                                   "};\n")), None)
    # 阳性对照必须落在**新的**可接受形态之外：真身的右操作数是长量 bit（无 (int) 强转），
    # 所以这里的有符号基底也必须写成同一形态，才能证明「松掉 (int) 之后有符号基底仍被抓」。
    run("位集合移位基底写成有符号（bit63 未定义行为）",
        selftest_sources(cb=gate(SELFTEST_CB),
                         serializ=("class PlayerAuthInput {\n"
                                   "    std::vector<unsigned char> Serializ() override {\n"
                                   "        __int64 KeyMode = 0;\n"
                                   "        const int bit = (int)data;\n"
                                   "        if (bit >= 0 && bit < 64) {\n"
                                   "            KeyMode |= ((__int64)1 << bit);\n"
                                   "        }\n"
                                   "        bw.WriteVarUInt64(KeyMode);\n"
                                   "        return bw.vect();\n"
                                   "    }\n"
                                   "};\n")), None)
    run("调用了没有定义的函数（LNK 预演）",
        with_cb(lambda s: s.replace("add(START_FLYING);",
                                    "GetClientDimension(); add(START_FLYING);")), None)

    srcs = dict(HEALTHY)
    srcs[LOCALPLAYER_H] = ("void FlySetRequested(bool r);\n"
                           "void FlyArmGesture(int f) { m_fly.gestureStep = 1; }\n"
                           "FlyState FlyTickAdvance() { return m_fly; }\n")
    run("LocalPlayer 成员只声明不定义", srcs, None)

    srcs = dict(HEALTHY)
    srcs[CALLBACK] = "int main() { return 0; }\n"
    run("锚点腐烂（fly 区段找不到）", srcs, None)

    srcs = dict(HEALTHY)
    srcs[TOOLSWRAP] = "// [fly] 区段被整体删掉\n"
    run("Python 侧 [fly] 区段被删掉（锚点腐烂）", srcs, None)

    run("空文件（地板必须拦住，不许静默报 0 问题）",
        {ENUM_HEADER: "", CALLBACK: "", TOOLSWRAP: "", PARAMS_CPP: "", LOCALPLAYER_H: ""}, None)

    lines = []
    ok = True
    for name, got, want in cases:
        if want is None:
            good = got > 0
            expect = ">=1"
        else:
            good = (got == want)
            expect = str(want)
        lines.append("  %s  %-44s FAIL=%-3d (期望 %s)" % ("PASS" if good else "FAIL", name, got, expect))
        ok = ok and good
    lines.append("自检：%d/%d 通过" % (sum(1 for _, got, want in cases
                                        if (got > 0 if want is None else got == want)),
                                     len(cases)))
    return ok, lines


# --------------------------------------------------------------------------
def main():
    if "--selftest" in sys.argv:
        ok, lines = run_selftest()
        io.open(os.path.join(ROOT, "tools", "_fly_selftest.txt"), "w",
                encoding="utf-8").write("\n".join(lines) + "\n")
        print("\n".join(lines))
        return 0 if ok else 1

    rels = [ENUM_HEADER, CALLBACK, TOOLSWRAP, PARAMS_H, PARAMS_CPP, LOCALPLAYER_H]
    sources = {r: read(os.path.join(APP, r.replace("/", os.sep))) for r in rels}

    # 全工程 .cpp 的顶层定义名（F 不变量的判据面）
    cpp_defs = set()
    for dp, _dn, fns in os.walk(APP):
        if "include" in dp.split(os.sep):
            continue
        for fn in fns:
            if not fn.endswith(".cpp"):
                continue
            t = read(os.path.join(dp, fn))
            for m in re.finditer(
                    r"^([A-Za-z_][A-Za-z0-9_:\*&<>\s]*?)\b([A-Za-z_]\w*)\s*\([^;{]*\)\s*\{", t, re.M):
                cpp_defs.add(m.group(2))

    flags_names, flags_index = load_input_flags()
    findings, stats = check(sources, flags_names, flags_index, cpp_defs)

    nfail = sum(1 for lvl, _, _, _ in findings if lvl == "FAIL")
    nok = sum(1 for lvl, _, _, _ in findings if lvl == "OK")

    lines = [
        "协议表 = tools/minecraft-data_1.21.120_protocol.json  InputFlag.flags（%d 位）"
        % len(flags_names),
        "地板值 = " + " ".join("%s>=%d" % (k, v) for k, v in DEFAULT_FLOORS.items()),
        "实测   = " + " ".join("%s=%s" % (k, stats.get(k)) for k in
                               ("gate", "bits", "enum", "raw", "raw_call", "defs",
                                "members", "wire")),
        "OK=%d  FAIL=%d" % (nok, nfail),
        "",
    ]
    for lvl, rel, ln, msg in findings:
        where = ("%s:%d" % (rel, ln)) if ln else (rel or "-")
        lines.append("  %-4s %-40s %s" % (lvl, where, msg))
    text = "\n".join(lines) + "\n"
    io.open(os.path.join(ROOT, "tools", "_fly_report.txt"), "w", encoding="utf-8").write(text)
    print(text)
    return 1 if nfail else 0


if __name__ == "__main__":
    sys.exit(main())
