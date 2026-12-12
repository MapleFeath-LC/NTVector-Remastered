#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
TextPacket(9) 的 VQ 兼容层落点守门器。

## 它为什么存在

部署侧 `proton.py::_on_text_packet` 对同一条 TextPacket 触发**两个**事件：
    engine.trigger("OnTextPacket", [event_data])                           结构化 dict
    engine.trigger("on_text", [source_name, message, msg_type, parameters]) 4 参

⚠️ **本判据曾在第 96 轮被整体反转**。第 89 轮续 4 曾把 `on_text` 误当成「Vector 原有的
   3 参 (type, source, message)，现有插件依赖它，签名不能动」而**保留 3 参**，另加
   `on_text_full` 承载 4 参 —— 但真身 proton.py:100 与部署侧插件（main / webview）都按
   **4 参**取值（args[0]=source / args[1]=message / args[2]=type），而插件的首行恰是
   `if args[2] != 1: return`（按消息类型过滤），3 参会让 args[2] 落到 message 上 ⇒
   **所有依赖 on_text 的插件命令被静默跳过**（实测：`.tps` 无响应）。
   故 A1 判据从「必须保留 3 参」反转为「**必须是真身的 4 参**」，并新增 A1b 让期望的
   实参名顺序**从真身 proton.py 机械派生**（不再由本文件硬编码）。
   第 97 轮补：`on_text_full` 是上述误判的产物（真身无此名、全库零插件消费），已随
   on_text 修正为 4 参后**删除**；本守门器同步去掉其判据与变异，并加一条反向断言防止
   该自造别名复活。Text 包类仍须补全真身的 8 字段集与消息类型分支表。

⚠️ 这条链路没有运行时断言：删掉接线、改错 `on_text` 的参数个数/顺序、丢掉某组消息类型
   分支，程序照常构建启动，只是**插件静默收不到事件/收错字段/命令全失效**。故需静态守门器。

## 判据（全部在**剥注释后**的文本上匹配 —— 注释里满是这些标识符，不剥必假阳性）

  A. WIRED       —— CallbackManager::onText 必须（1）触发形态与真身一致的 `on_text`
                    （**4 参、顺序 (source, message, type, params)**），且（2）调用
                    TriggerTextCompatEvents。缺 1 = 插件命令全失效；缺 2 = 兼容层没接线。
                    A1b 进一步从真身 proton.py 派生出期望的实参名顺序再逐个比对
                    （真身缺失时降级为 WARN，不误红）。
  B. COMPAT      —— TriggerTextCompatEvents 必须触发结构化 `OnTextPacket`
                    （唯一参数为 event_data dict）。缺 = 兼容层没接线。
                    反向：兼容层**不得**再出现自造别名 `on_text_full`（真身无此名）。
  C. FIELDS      —— Text.h 必须含 8 字段集（type/needs_translation/source_name/
                    message/parameters/xuid/platform_chat_id/filtered_message），
                    且保留既有消费字段（_data/_data2/SysMsg/PlayerID）。
  D. BRANCHES    —— Text.cpp 必须有三组消息类型分支：1|7|8、0|5|6、2|3|4|10。
                    ⚠ 漏掉任何一组 = 该组消息的字段永远为空（原实现就漏了 0/5/6）。
  E. HARNESS     —— 对照实验三件套齐备，且脚本保留「cmp 证明变异副本确与真身不同」。

## 自检 + 阳性对照

`--selftest` 用真实语料当基线（必须 0 FAIL），再逐条注入变异，每条必须被抓到。
任一变异逃逸 ⇒ 本检查器不可信，退出码非 0。
"""
import io
import os
import re
import sys

ROOT = r"E:/source_code/Vector_312/Vector"
APP = os.path.join(ROOT, "application")
TOOLS = os.path.join(ROOT, "tools")

F_CB = "Core/CallbackManager.cpp"
F_TH = "Packets/Text.h"
F_TC = "Packets/Text.cpp"
KEY_FILES = [F_CB, F_TH, F_TC]
FLOOR_KEY_FILES = 3


def strip_comments(src):
    """剥 // 行注释与 /* */ 块注释（注释里满是这些标识符，不剥必假阳性）。"""
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return "\n".join(out)


def blank_literals(src):
    """把字符串/字符字面量里的花括号替换成占位符。
    字面量里的 `{` `}`（如拼接 JSON 的 "{\"CommandOrigin\":"）会破坏朴素的配平计数，
    让 extract_braced_block 误判「函数体没闭合」。字面量内容不参与结构判据，替换安全。
    """
    out = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c in "\"'":
            quote = c
            j = i + 1
            out.append(quote)
            while j < n:
                if src[j] == "\\":
                    out.append(src[j:j + 2])
                    j += 2
                    continue
                if src[j] == quote or src[j] == "\n":
                    break
                out.append("_" if src[j] in "{}" else src[j])
                j += 1
            if j < n and src[j] == quote:
                out.append(quote)
                j += 1
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def read(rel):
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8", errors="replace").read()
    except OSError:
        return None


def read_tool(name):
    try:
        return io.open(os.path.join(TOOLS, name), encoding="utf-8", errors="replace").read()
    except OSError:
        return None


# 真身 proton.py（A1b 的契约来源）。真身缺失时 A1b 降级为 WARN，不误红。
REAL_PROTON = "E:/source_code/Vector_312/Launcher/Vector-Android-Launcher/source/proton.py"

# 真身字段名 -> C++ 侧实参可接受的写法。
# ⚠ 这是**显式的工程适配表**（真身用的名字不能直接当 C++ 标识符），而非期望值硬编码：
#   期望的**个数与顺序**全部由真身 proton.py 机械派生，本表只负责「同一语义的两种写法」。
REAL_TO_CPP = {
    "source_name": r"source_name|_data\b",
    "message":     r"message|_data2\b",
    "msg_type":    r"(?:msg_)?type\b",
    "parameters":  r"param",
}


def read_real():
    try:
        return io.open(REAL_PROTON, encoding="utf-8", errors="replace").read()
    except OSError:
        return None


def cxx_on_text_args(body):
    """取 `trigger("on_text", ...)` 的实参表（body 须已剥注释）。

    返回实参字符串列表；找不到返回 None。实参内不含顶层逗号
    （形态为 `rpc.member` / `(int)rpc.type` / 裸标识符），故按顶层逗号切分即可。
    """
    # trigger 与 triggerAsync 是同一条 on_text 通路（一个同步派发、一个入队异步），
    # 判据只看实参顺序，两种调用都接受。
    m = re.search(r'trigger(?:Async)?\s*\(\s*"on_text"\s*,([^;]*)\)\s*;', body, re.S)
    if not m:
        return None
    inner = m.group(1)
    args, depth, cur = [], 0, ""
    for ch in inner:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            args.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        args.append(cur)
    return [a.strip() for a in args]


def extract_braced_block(src, name_re):
    """按花括号配平抽取匹配 name_re 的那一段。返回 (起始行号, 文本) 或 (0, None)。"""
    lines = src.splitlines()
    for start, line in enumerate(lines):
        if not name_re.search(line):
            continue
        depth = 0
        begun = False
        body = []
        for i in range(start, len(lines)):
            cur = lines[i]
            body.append(cur)
            depth += cur.count("{")
            if cur.count("{"):
                begun = True
            depth -= cur.count("}")
            if begun and depth <= 0:
                return i + 1, "\n".join(body)
    return 0, None


# ---------------------------------------------------------------- 判据

def scan(sources):
    findings = []
    stats = {"key_files_hit": 0, "checks": 0}

    for k in KEY_FILES:
        if sources.get(k):
            stats["key_files_hit"] += 1

    cb = blank_literals(strip_comments(sources.get(F_CB) or ""))
    th = blank_literals(strip_comments(sources.get(F_TH) or ""))
    tc = blank_literals(strip_comments(sources.get(F_TC) or ""))

    # ---- A. 接线 ----
    stats["checks"] += 1
    _, body = extract_braced_block(cb, re.compile(r"\bvoid\s+CallbackManager::onText\s*\("))
    if body is None:
        findings.append(("FAIL", F_CB, 0, "找不到 CallbackManager::onText 定义（事件接线点缺失）"))
    else:
        # A1：on_text 必须是**真身的 4 参** [source_name, message, msg_type, parameters]。
        # ⚠ 第 96 轮前这里断言的是「必须保留 3 参 (type, source, message)」—— 那条判据
        #   把移植偏差锁成了契约，使插件命令长期静默失效（插件按 args[2] 判消息类型）。
        if not re.search(r'trigger(?:Async)?\s*\(\s*"on_text"\s*,\s*[^,]*source_name[^,]*,\s*'
                         r'[^,]*message[^,]*,\s*[^,]*(?:msg_)?type\b[^,]*,\s*[^)]+\)', body):
            findings.append(("FAIL", F_CB, 0,
                             "on_text 不是真身的 4 参 (source, message, type, params) —— "
                             "插件首行按 args[2] 判消息类型，3 参/错序会让命令全部静默失效"))
        # A1b：期望的实参名顺序**从真身 proton.py 机械派生**，再逐个比对（防再次写反）
        real = read_real()
        if real is None:
            findings.append(("WARN", "真身 proton.py", 0,
                             "真身缺失 ⇒ A1b（on_text 实参名顺序派生）跳过"))
        else:
            rm = re.search(r'engine\.trigger\(\s*"on_text"\s*,\s*\[(.*?)\]\s*\)', real, re.S)
            if not rm:
                findings.append(("FAIL", "真身 proton.py", 0,
                                 '真身未找到 engine.trigger("on_text", [...]) —— 契约来源缺失'))
            else:
                want = [x.strip() for x in rm.group(1).split(",") if x.strip()]
                got = cxx_on_text_args(body)
                if got is None:
                    findings.append(("FAIL", F_CB, 0, "无法解析 C++ 侧 on_text 的实参表"))
                elif len(got) != len(want):
                    findings.append(("FAIL", F_CB, 0,
                                     "on_text 实参个数 %d != 真身 %d %s"
                                     % (len(got), len(want), want)))
                else:
                    for idx, (w, g) in enumerate(zip(want, got)):
                        pat = REAL_TO_CPP.get(w)
                        if pat is None:
                            findings.append(("WARN", "tools/_audit_on_text.py", 0,
                                             "真身字段 %r 未登记 C++ 映射（该位置跳过）" % w))
                        elif not re.search(pat, g):
                            findings.append(("FAIL", F_CB, 0,
                                             "on_text 第 %d 个实参 %r 与真身字段 %r 不符"
                                             % (idx + 1, g, w)))
        # A2：兼容层接线
        if not re.search(r"\bTriggerTextCompatEvents\s*\(", body):
            findings.append(("FAIL", F_CB, 0,
                             "onText 未调用 TriggerTextCompatEvents —— VQ 兼容层没接线"))

    # ---- B. 兼容层事件（只补真身的结构化 OnTextPacket；on_text 由 onText 直接触发）----
    stats["checks"] += 1
    _, cbody = extract_braced_block(cb, re.compile(r"\bvoid\s+TriggerTextCompatEvents\s*\("))
    if cbody is None:
        findings.append(("FAIL", F_CB, 0, "找不到 TriggerTextCompatEvents 定义"))
    else:
        if not re.search(r'"OnTextPacket"', cbody):
            findings.append(("FAIL", F_CB, 0, "兼容层未触发结构化 OnTextPacket"))
        # on_text_full 已于第 97 轮删除（真身无此名、全库零插件消费）。若它复活，说明有人又
        # 把「on_text 是 3 参、需另造 4 参别名」的错误前提捡了回来 —— 与真身契约相悖。
        if re.search(r'"on_text_full"', cbody):
            findings.append(("FAIL", F_CB, 0,
                             "兼容层又出现自造别名 on_text_full（真身无此名，须删除）"))

    # ---- C. 字段集 ----
    stats["checks"] += 1
    for fld in ("needs_translation", "source_name", "message", "parameters",
                "xuid", "platform_chat_id", "filtered_message"):
        if not re.search(r"\b%s\b" % fld, th):
            findings.append(("FAIL", F_TH, 0, "Text.h 缺少 VQ 兼容层字段 %s" % fld))
    for fld in ("_data", "_data2", "SysMsg", "PlayerID"):
        if not re.search(r"\b%s\b" % fld, th):
            findings.append(("FAIL", F_TH, 0, "Text.h 丢掉了既有消费字段 %s（会破坏现有插件）" % fld))
    if not re.search(r'\bparameters\b\s*;', th):
        findings.append(("FAIL", F_TH, 0, "Text.h 的 parameters 应为容器（std::vector<std::string>）"))

    # ---- D. 消息类型分支表 ----
    stats["checks"] += 1
    # ⚠ 类型字段既可能是裸形参 `type`（反序列化侧），也可能是成员访问
    #   `out.type`（序列化侧 putTypeFields）。判据只认裸形参时，成员访问那一侧
    #   恒不命中 ⇒ 两条假 FAIL（第 99 轮实证）。故每处比较都允许可选成员前缀。
    T = r"(?:\w+\s*\.\s*)?type"
    branches = [
        (T + r"\s*==\s*1\s*\|\|\s*" + T + r"\s*==\s*7\s*\|\|\s*" + T + r"\s*==\s*8",
         "1|7|8(chat/whisper/announcement)"),
        (T + r"\s*==\s*0\s*\|\|\s*" + T + r"\s*==\s*5\s*\|\|\s*" + T + r"\s*==\s*6",
         "0|5|6(raw/tip/system)"),
        # 10 这一项在两套布局里都带条件：序列化侧 `(out.type == 10 && !newSchema)`、
        # 反序列化侧 `(!modern && type == 10)`。判据必须允许条件前缀，否则恒不命中。
        (T + r"\s*==\s*2\s*\|\|\s*" + T + r"\s*==\s*3\s*\|\|\s*" + T +
         r"\s*==\s*4\s*\|\|\s*(?:\([^()]*?&&\s*)?\(?\s*" + T + r"\s*==\s*10",
         "2|3|4|10(translation/popup/jukebox/command)"),
    ]
    for pat, label in branches:
        if not re.search(pat, tc):
            findings.append(("FAIL", F_TC, 0,
                             "Text.cpp 缺少 %s 的消息类型分支 —— 该组消息的字段会永远是空" % label))
    # 尾部三字段必须是**条件读**（真身 `if pkt.remaining(data, off) > 0`）。
    # ⚠ 判据要**落在字段赋值那一行**上，不能只数「文件里有多少个 remaining() > 0」：
    #   文件里另有 sub-chunk 循环（:180）与 hasFiltered 内层（:238）两处同形守卫，
    #   把阈值定成 3 时，删掉整个 else 分支的三处守卫仍能凑够数 ⇒ 变异逃逸。
    #   两套布局各 3 个尾部字段，其中 898 的 filtered_message 由 hasFiltered 内层
    #   `if (out.hasFiltered && br.remaining() > 0)` 守卫（同一行带字段名，故一并计入），
    #   合计应为 5 处；少任何一处都意味着该字段会对截断包越界读。
    guard_n = len(re.findall(
        r"if\s*\(\s*br\.remaining\(\)\s*>\s*0\s*[)&]*\s*(?:&&\s*)?\)?\s*out\."
        r"(?:xuid|platformChatId|filteredMessage)\b", tc))
    if guard_n < 5:
        findings.append(("FAIL", F_TC, 0,
                         "Text.cpp 的尾部字段只有 %d/5 处同行 remaining() 守卫 —— "
                         "截断包会对越界位置读取（真身是三处条件读）" % guard_n))

    # ---- E. 对照实验齐备 ----
    stats["checks"] += 1
    for fn in ("text_packet_equiv_test.sh", "text_packet_equiv_check.cpp",
               "_gen_text_packet_cases.py"):
        if read_tool(fn) is None:
            findings.append(("FAIL", "tools/" + fn, 0, "对照实验文件缺失"))
    tsh = read_tool("text_packet_equiv_test.sh") or ""
    if tsh:
        if not re.search(r"cmp\s+-s\s+application/Packets/Text\.cpp", tsh):
            findings.append(("FAIL", "tools/text_packet_equiv_test.sh", 0,
                             "阳性对照缺少『cmp 证明变异副本确与真身不同』这一条"))
        if not re.search(r"_gen_text_packet_cases\.py", tsh):
            findings.append(("FAIL", "tools/text_packet_equiv_test.sh", 0,
                             "脚本未调用期望值生成器（期望值可能被手写）"))

    return findings, stats


# ---------------------------------------------------------------- 变异（阳性对照）

def _mutations(sources):
    def with_cb(t):
        s = dict(sources); s[F_CB] = t; return s

    def with_th(t):
        s = dict(sources); s[F_TH] = t; return s

    def with_tc(t):
        s = dict(sources); s[F_TC] = t; return s

    cb = sources.get(F_CB) or ""
    th = sources.get(F_TH) or ""
    tc = sources.get(F_TC) or ""
    muts = []

    def rep(txt, label, old, new):
        """唯一替换 —— 命中次数必须恰好为 1，否则抛错。

        ⚠ 第 96 轮踩坑：文件中存在**逐字相同**的多处调用时（当时 `on_text` 与其别名
          `on_text_full` 的实参表完全相同），替换串若不带消歧前缀，`str.replace(..., 1)`
          会命中**先出现的那一处**，于是目标行根本没变 ⇒ 变异"逃逸"，看起来像判据没有
          检测力（实为变异没打中目标）。
          自检原有的 `changed` 只能发现「文件完全没变」，发现不了「改错了行」。
        """
        n = txt.count(old)
        if n != 1:
            raise RuntimeError("变异『%s』的替换串命中 %d 次（需恰好 1 次）—— 必须把"
                               "替换串扩展到唯一，否则可能改错目标造成假逃逸"
                               % (label, n))
        return txt.replace(old, new, 1)

    # A1：退回移植偏差 —— on_text 变回 3 参 (type, source, message)
    L = "A1 on_text 退回 3 参 (type, source, message)"
    muts.append((L, with_cb(rep(
        cb, L,
        'engine.trigger("on_text", rpc.source_name, rpc.message, (int)rpc.type, params);',
        'engine.trigger("on_text", rpc.type, rpc._data, rpc._data2);'))))

    # A1b：个数对但顺序错位（message 与 source 互换）—— 仅数个数兜不住，故
    #      A1 锚定「首实参必须是 source_name」、A1b 再逐位与真身派生结果比对
    L = "A1b on_text 参数顺序错位 (message, source, ...)"
    muts.append((L, with_cb(rep(
        cb, L,
        'engine.trigger("on_text", rpc.source_name, rpc.message,',
        'engine.trigger("on_text", rpc.message, rpc.source_name,'))))

    # A1c：个数与位置都对，只有第 4 参语义退化（params -> xuid）——
    #      A1 只看「第 4 位非空」，抓不到；**只有 A1b 的逐位真身派生能抓**
    #      （这条变异就是 A1b 独立检测力的阳性对照）
    L = "A1c on_text 第 4 参语义退化 (params -> xuid)"
    muts.append((L, with_cb(rep(
        cb, L,
        'engine.trigger("on_text", rpc.source_name, rpc.message, (int)rpc.type, params);',
        'engine.trigger("on_text", rpc.source_name, rpc.message, (int)rpc.type, rpc.xuid);'))))

    # A2：整条兼容层接线删掉
    L = "A2 删掉 TriggerTextCompatEvents 调用"
    muts.append((L, with_cb(rep(cb, L,
                                "TriggerTextCompatEvents(rpc);", "/* disabled */;"))))

    # A3：把已删除的自造别名 on_text_full 复活（判据 B 反向断言的阳性对照）
    L = "A3 复活自造别名 on_text_full"
    muts.append((L, with_cb(rep(
        cb, L,
        'engine.trigger("OnTextPacket", one);',
        'engine.trigger("on_text_full", one);\n            engine.trigger("OnTextPacket", one);'))))

    # B1：删掉 OnTextPacket 触发
    L = "B1 删掉 OnTextPacket"
    muts.append((L, with_cb(rep(cb, L,
                                'engine.trigger("OnTextPacket", one);',
                                'engine.trigger("OnTextPacketX", one);'))))

    # C1：丢掉 parameters 字段
    L = "C1 Text.h 丢掉 parameters 字段"
    muts.append((L, with_th(rep(th, L,
                                "std::vector<std::string> parameters;",
                                "// parameters removed"))))

    # C2：丢掉既有消费字段 _data2（破坏现有插件）
    L = "C2 Text.h 丢掉既有 _data2 字段"
    muts.append((L, with_th(rep(th, L, "std::string _data2;", "// _data2 removed"))))

    # D1：删掉 RAW/TIP/SYSTEM 分支
    L = "D1 Text.cpp 删掉 0|5|6 分支"
    muts.append((L, with_tc(rep(tc, L,
                                "out.type == 0 || out.type == 5 || out.type == 6",
                                "out.type == 4242"))))

    # D2：删掉 2|3|4|10 分支 —— 序列化侧 (out.type) 与反序列化侧 (裸 type) 各一处，
    #     两处都要删：只删一侧时另一侧仍满足判据 ⇒ 变异会逃逸（本轮实证）。
    L = "D2 Text.cpp 删掉 2|3|4|10 分支"
    t2 = rep(tc, L,
             "out.type == 2 || out.type == 3 || out.type == 4 || (out.type == 10 && !newSchema)",
             "out.type == 4243")
    t2 = rep(t2, L,
             "type == 2 || type == 3 || type == 4 || (!modern && type == 10)",
             "type == 4244")
    muts.append((L, with_tc(t2)))

    # D3：尾部三字段改成无条件读
    L = "D3 Text.cpp 尾部三字段去掉 remaining() 守卫"
    # 删掉 860 分支的 xuid 守卫（保留赋值，只去掉条件）—— 计数下降 1 即应被抓到。
    muts.append((L, with_tc(rep(tc, L,
                                "        if (br.remaining() > 0) out.xuid           = readLengthPrefixed(br, br.ReadVarUInt());\n",
                                "        out.xuid           = readLengthPrefixed(br, br.ReadVarUInt());\n"))))

    return muts


def load_sources():
    return {k: read(k) for k in KEY_FILES}


def main():
    selftest = "--selftest" in sys.argv
    sources = load_sources()

    findings, stats = scan(sources)
    fails = [f for f in findings if f[0] == "FAIL"]
    warns = [f for f in findings if f[0] == "WARN"]

    print("scanned key files: %d/%d" % (stats["key_files_hit"], FLOOR_KEY_FILES))
    print("checks: %d" % stats["checks"])
    if stats["key_files_hit"] < FLOOR_KEY_FILES:
        print("FAIL 关键文件命中不足（扫描面塌了）")
        return 1

    for lvl, f, ln, msg in findings:
        print("%-5s %s%s  %s" % (lvl, f, (":%d" % ln) if ln else "", msg))

    if not selftest:
        print("on_text 兼容层一致性: FAIL=%d WARN=%d" % (len(fails), len(warns)))
        print("PASS" if not fails else "FAIL")
        return 1 if fails else 0

    # ---- 自检：基线必须干净，且每条变异必须被抓到 ----
    ok = True
    if fails:
        print("自检失败：基线语料本应 0 FAIL，实际 %d" % len(fails))
        ok = False

    base_keys = set((f[1], f[3]) for f in fails)
    try:
        muts = _mutations(sources)
    except RuntimeError as exc:
        # 替换串不唯一 = 变异可能打错目标，此刻的自检结果不可信，直接判失败
        print("自检失败：%s" % exc)
        print("SELFTEST: FAIL")
        return 1
    for name, mutated in muts:
        changed = any(mutated.get(k) != sources.get(k) for k in KEY_FILES)
        if not changed:
            print("自检失败：变异『%s』未能改动语料（替换没生效）" % name)
            ok = False
            continue
        mfind, _ = scan(mutated)
        mfails = [f for f in mfind if f[0] == "FAIL"]
        fresh = [f for f in mfails if (f[1], f[3]) not in base_keys]
        if not fresh:
            print("自检失败：变异『%s』逃逸（未产生新的 FAIL）" % name)
            ok = False
        else:
            print("  变异『%s』已捕获：%s" % (name, fresh[0][3]))

    print("SELFTEST: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
