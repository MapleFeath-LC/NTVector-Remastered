#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
框架级 RPC（on_rpc）C++ 化落点守门器。

## 它为什么存在

真身 `source/init.py` 的 `_on_rpc` 曾负责四条框架命令（S2CHeartBeat /
GetStartType / GetMCPCheckNum / c）与整条 MCP 反作弊校验链。这些已迁到 C++：

    Core/McpRpcLogic.h    纯逻辑：分派计划、反作弊链、msgpack 构造（可独立编译）
    Core/McpRpcHandler.cpp  IO 薄壳：解析载荷、取 Params、发包、派发 uid2id
    Core/CallbackManager.cpp onPyRpc 的唯一接线点

⚠️ 这条链路**没有任何运行时断言**：一旦有人把接线删掉、把四条命令名改掉、
   把关键协议常量（RC4 密钥 / 固定时间戳 / uid 阈值）改掉，程序照常构建、
   照常启动，只是**服务端会判定违规并把玩家踢下线**。所以必须有静态守门器。

## 判据（全部在**剥注释后**的文本上匹配 —— 注释里满是这些标识符，不剥必假阳性）

  A. WIRED       —— CallbackManager::onPyRpc 必须 `if (McpRpc::HandlePayload(...)) return;`
                    （C++ 已处理的命令不得再派发给 Python，否则双份回包）。
  B. COMMANDS    —— McpRpcLogic.h 必须含四条命令名字面量与四个构造器/计划函数。
  C. CONSTANTS   —— 关键协议常量必须在场（RC4 密钥 12 字节、固定时间戳 1748429465、
                    uid 阈值 2147483647、偏移 141、raw 拼接 "False[]3"）。
  D. LAYERING    —— McpRpcLogic.h 不得引入 Python.h / ConnectInstance（分层被破坏
                    后对照实验就编译不了，可测性随之丧失）。
  E. HARNESS     —— 对照实验四件套齐备，且变异体编译的 -I 顺序正确
                    （`-I "$MUT_DIR"` 必须在 INC_COMMON 展开之前；顺序反了
                     阳性对照会「恒过」而毫无告警）；阳性对照 >= 2 个，
                     且第二个必须**确认转红的正是 uid2id 形状断言**（否则等于没测到）。
  F. EVENTARG    —— 事件实参必须**原样**交付给 handler（真身 `engine.trigger(name, x)` 的语义）：
                      * engine.cpp 的 trigger_event 不得对 args_array 设 list/tuple 类型门；
                      * engine_trigger 不得把非 list/tuple 实参包装成新 list。
                    真身 uid2id 的载荷就是服务端下发的 msgpack map / scalar
                    （_mcp_rpc_cases.inc 的 c_cmd_map ⇒ dict、c_cmd_scalar ⇒ str），
                    设门 = 该事件在真机上被静默丢弃并刷 ERROR（第 92 轮实机日志复现过）。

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
F_LOGIC = "Core/McpRpcLogic.h"
F_HANDLER = "Core/McpRpcHandler.cpp"
F_ENGINE = "Python/engine.cpp"
KEY_FILES = [F_CB, F_LOGIC, F_HANDLER, F_ENGINE]
FLOOR_KEY_FILES = 4


def strip_comments(src):
    """剥 // 行注释与 /* */ 块注释。注释里满是这些标识符，不剥必假阳性。"""
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return "\n".join(out)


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

    cb = strip_comments(sources.get(F_CB) or "")
    logic = strip_comments(sources.get(F_LOGIC) or "")
    handler = strip_comments(sources.get(F_HANDLER) or "")
    engine_cpp = strip_comments(sources.get(F_ENGINE) or "")

    # ---- A. 接线 ----
    stats["checks"] += 1
    _, body = extract_braced_block(cb, re.compile(r"\bvoid\s+CallbackManager::onPyRpc\s*\("))
    if body is None:
        findings.append(("FAIL", F_CB, 0,
                         "找不到 CallbackManager::onPyRpc 定义（RPC 接线点缺失）"))
    else:
        if not re.search(r"McpRpc::HandlePayload\s*\(", body):
            findings.append(("FAIL", F_CB, 0,
                             "onPyRpc 未调用 McpRpc::HandlePayload —— C++ 落点没接线"))
        elif not re.search(r"if\s*\(\s*McpRpc::HandlePayload\s*\([^;{}]*\)\s*return\s*;", body):
            findings.append(("FAIL", F_CB, 0,
                             "onPyRpc 在 C++ 已识别时仍继续派发 on_rpc ⇒ 与 Python 侧"
                             "双份回包（服务端会判违规）"))
        if not re.search(r'triggerBytes\s*\(\s*"on_rpc"', body):
            findings.append(("WARN", F_CB, 0,
                             "onPyRpc 不再为『未识别命令』兜底派发 on_rpc；插件自定义 RPC 会失效"))

    # ---- B. 命令字面量与构造器 ----
    stats["checks"] += 1
    for name in ("S2CHeartBeat", "GetStartType", "GetMCPCheckNum"):
        if '"%s"' % name not in logic:
            findings.append(("FAIL", F_LOGIC, 0, "McpRpcLogic.h 缺少命令字面量 \"%s\"" % name))
    if not re.search(r'==\s*"c"', logic):
        findings.append(("FAIL", F_LOGIC, 0, 'McpRpcLogic.h 缺少 "c" 命令分支'))
    for fn in ("BuildHbAddonsFinished", "BuildHbC2S", "BuildSetMcpCheckNum",
               "BuildSetStartType", "BuildCalcCheckNum", "PlanFor"):
        if not re.search(r"\b%s\s*\(" % fn, logic):
            findings.append(("FAIL", F_LOGIC, 0, "McpRpcLogic.h 缺少 %s()" % fn))

    # ---- C. 关键协议常量 ----
    stats["checks"] += 1
    if not re.search(r"0x8D\s*,\s*0x06\s*,\s*0xE8\s*,\s*0xC8\s*,\s*0xB7\s*,\s*0xD7", logic):
        findings.append(("FAIL", F_LOGIC, 0,
                         "反作弊 RC4 密钥字节序列不在场（8D 06 E8 C8 B7 D7 ...）"))
    if "1748429465" not in logic:
        findings.append(("FAIL", F_LOGIC, 0, "C2SHeartBeat 的固定时间戳 1748429465 不在场"))
    if "2147483647" not in logic:
        findings.append(("FAIL", F_LOGIC, 0, "uid 分支阈值 2147483647 不在场"))
    if not re.search(r"offset\s*=\s*141\b", logic):
        findings.append(("FAIL", F_LOGIC, 0, "MCP 载荷偏移 141 不在场"))
    if '"False[]3"' not in logic:
        findings.append(("FAIL", F_LOGIC, 0, 'raw 拼接字面量 "False[]3" 不在场'))

    # ---- D. 分层（Logic 必须保持纯逻辑，可独立编译）----
    stats["checks"] += 1
    for bad, why in ((r"\bPython\.h\b", "引入了 Python.h"),
                     (r"\bConnectInstance\b", "引用了 ConnectInstance")):
        if re.search(bad, logic):
            findings.append(("FAIL", F_LOGIC, 0,
                             "McpRpcLogic.h %s —— 分层被破坏，对照实验将无法独立编译" % why))
    if not re.search(r"#\s*include\s*<openssl/md5\.h>", logic):
        findings.append(("WARN", F_LOGIC, 0, "未显式包含 <openssl/md5.h>（md5 依赖来源不清晰）"))

    # ---- E. 对照实验齐备 + 变异 -I 顺序 ----
    stats["checks"] += 1
    for fn in ("mcp_rpc_equiv_test.sh", "mcp_rpc_equiv_check.cpp",
               "_gen_mcp_rpc_cases.py", "rotor_ref_cli.cpp"):
        if read_tool(fn) is None:
            findings.append(("FAIL", "tools/" + fn, 0, "对照实验文件缺失"))
    tsh = read_tool("mcp_rpc_equiv_test.sh") or ""
    if tsh:
        # 每个变异体的 -I 都必须在 INC_COMMON 之前（含阳性对照 2 的 $MUT_DIR2）
        mut_dirs = re.findall(r'-I\s+"(\$MUT_DIR[0-9]*)"', tsh)
        if not mut_dirs:
            findings.append(("FAIL", "tools/mcp_rpc_equiv_test.sh", 0,
                             "找不到任何 `-I \"$MUT_DIR...\"` 变异编译 —— 阳性对照缺失"))
        for md in mut_dirs:
            if not re.search(r'-I\s+"%s"\s+"\$\{INC_COMMON\[@\]\}"' % re.escape(md), tsh):
                findings.append(("FAIL", "tools/mcp_rpc_equiv_test.sh", 0,
                                 "变异体编译未把 -I \"%s\" 排在 INC_COMMON 之前 ⇒ "
                                 "阳性对照会恒过（第 88 轮踩过的坑）" % md))
        if len(mut_dirs) < 2:
            findings.append(("FAIL", "tools/mcp_rpc_equiv_test.sh", 0,
                             "阳性对照少于 2 个 —— uid2id 形状断言缺少自己的对照"))
        if not re.search(r"cmp\s+-s\s+application/Core/McpRpcLogic\.h", tsh):
            findings.append(("FAIL", "tools/mcp_rpc_equiv_test.sh", 0,
                             "阳性对照缺少『cmp 证明变异副本确与真身不同』这一条"))
        # 阳性对照 2 必须确认「转红的确实是 uid2id 形状断言」，而不是被别的断言连带打掉
        if not re.search(r'grep\s+-q\s+"uid2id arg type exp="', tsh):
            findings.append(("FAIL", "tools/mcp_rpc_equiv_test.sh", 0,
                             "阳性对照 2 未校验『转红的就是 uid2id 形状断言本身』—— "
                             "变异体可能只是被别的断言连带打掉，等于没测到"))

    # ---- F. 事件实参原样交付（uid2id 的载荷是 map/scalar，不得被类型门拦掉）----
    stats["checks"] += 1
    _, te_body = extract_braced_block(engine_cpp, re.compile(r"\bvoid\s+trigger_event\s*\("))
    if te_body is None:
        findings.append(("FAIL", F_ENGINE, 0, "找不到 trigger_event 定义（事件派发入口缺失）"))
    elif re.search(r"\bPy(List|Tuple)_Check\b", te_body):
        findings.append(("FAIL", F_ENGINE, 0,
                         "trigger_event 又对 args_array 设了 list/tuple 类型门 —— 真身 "
                         "engine.trigger(name, x) 把 x **原样**交给 handler（uid2id 的载荷就是 "
                         "dict / str，见 _mcp_rpc_cases.inc 的 c_cmd_map / c_cmd_scalar），"
                         "设门 = 该事件在真机上被静默丢弃并刷 ERROR"))

    _, et_body = extract_braced_block(engine_cpp, re.compile(r"\bengine_trigger\s*\("))
    if et_body is None:
        findings.append(("FAIL", F_ENGINE, 0, "找不到 engine_trigger 定义（Python 侧 trigger 入口缺失）"))
    elif re.search(r"\bPyList_New\s*\(\s*1\s*\)", et_body):
        findings.append(("FAIL", F_ENGINE, 0,
                         "engine_trigger 又把非 list/tuple 实参包装成新 list —— handler 会收到 "
                         "[payload] 而非 payload，并与 --impl=cpp 通道"
                         "（Core/McpRpcHandler.cpp 的 TriggerUid2Id 直调 trigger_event）"
                         "给出**形状不同的同名事件**"))

    _, t2i_body = extract_braced_block(handler, re.compile(r"\bTriggerUid2Id\s*\("))
    if t2i_body is None:
        findings.append(("FAIL", F_HANDLER, 0, "找不到 TriggerUid2Id 定义（uid2id 派发点缺失）"))
    elif re.search(r"\bPy(List|Tuple)_New\b", t2i_body):
        findings.append(("FAIL", F_HANDLER, 0,
                         "TriggerUid2Id 把 uid2id 载荷包装成了 list/tuple —— 真身 "
                         "engine.trigger(name, x) 把 x **原样**交给 handler（真身 handler 一律单参签名，"
                         "如 init.py 的 _on_rpc(args) 内部用 args[0]），包装会让插件收到 "
                         "[payload] 而非 payload"))

    return findings, stats


# ---------------------------------------------------------------- 变异（阳性对照）

def _mutations(sources):
    def with_cb(t):
        s = dict(sources); s[F_CB] = t; return s

    def with_logic(t):
        s = dict(sources); s[F_LOGIC] = t; return s

    def with_engine(t):
        s = dict(sources); s[F_ENGINE] = t; return s

    def with_handler(t):
        s = dict(sources); s[F_HANDLER] = t; return s

    cb = sources.get(F_CB) or ""
    logic = sources.get(F_LOGIC) or ""
    engine_cpp = sources.get(F_ENGINE) or ""
    handler_src = sources.get(F_HANDLER) or ""
    muts = []

    muts.append(("A1 去掉 return（C++ 处理后仍派发 on_rpc）",
                 with_cb(cb.replace(
                     "if (McpRpc::HandlePayload(rpc.rpcdata, m_session)) return;",
                     "McpRpc::HandlePayload(rpc.rpcdata, m_session);", 1))))

    muts.append(("A2 整条接线删掉",
                 with_cb(cb.replace("McpRpc::HandlePayload(", "HandlePayloadDisabled(", 1))))

    muts.append(("B1 删掉 GetMCPCheckNum 字面量与分支",
                 with_logic(logic.replace('"GetMCPCheckNum"', '"XGetMCPCheckNum"'))))

    muts.append(("B2 删掉 PlanFor",
                 with_logic(logic.replace("inline RpcPlan PlanFor(", "inline RpcPlan PlanForX("))))

    muts.append(("C1 改掉固定时间戳",
                 with_logic(logic.replace("1748429465", "1748429466"))))

    muts.append(("C2 改掉 RC4 密钥首字节",
                 with_logic(logic.replace("0x8D, 0x06, 0xE8, 0xC8", "0x8D, 0x06, 0xE8, 0xC9"))))

    muts.append(("D1 在 Logic 里塞 Python.h",
                 with_logic(logic.replace("#include <openssl/md5.h>",
                                          "#include <openssl/md5.h>\n#include <Python.h>", 1))))

    muts.append(("D2 在 Logic 里引用 ConnectInstance",
                 with_logic(logic.replace("namespace McpRpcLogic {",
                                          "class ConnectInstance;\nnamespace McpRpcLogic {", 1))))

    # F1/F2：还原「第 92 轮修掉的那个缺陷」的两种形态
    muts.append(("F1 trigger_event 重新加回 list/tuple 类型门",
                 with_engine(engine_cpp.replace(
                     "if (!event_handlers || !args_array) return;",
                     "if (!event_handlers || !args_array) return;\n"
                     "    if (!PyList_Check(args_array) && !PyTuple_Check(args_array)) return;", 1))))

    muts.append(("F2 engine_trigger 重新把裸值包装成 list",
                 with_engine(engine_cpp.replace(
                     "    else {\n        Py_INCREF(args_array);\n    }",
                     "    else if (!PyList_Check(args_array) && !PyTuple_Check(args_array)) {\n"
                     "        PyObject* temp = args_array;\n"
                     "        args_array = PyList_New(1);\n"
                     "        Py_INCREF(temp);\n"
                     "        PyList_SetItem(args_array, 0, temp);\n"
                     "    }\n"
                     "    else {\n        Py_INCREF(args_array);\n    }", 1))))

    muts.append(("F3 TriggerUid2Id 把 uid2id 载荷包成单元素 list",
                 with_handler(handler_src.replace(
                     '        engine.trigger("uid2id", obj);',
                     "        { PyObject* one = PyList_New(1); PyList_SetItem(one, 0, obj);\n"
                     '          engine.trigger("uid2id", one); Py_DECREF(one); }', 1))))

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
        print("RPC 落点一致性: FAIL=%d WARN=%d" % (len(fails), len(warns)))
        print("PASS" if not fails else "FAIL")
        return 1 if fails else 0

    # ---- 自检：基线必须干净，且每条变异必须被抓到 ----
    ok = True
    if fails:
        print("自检失败：基线语料本应 0 FAIL，实际 %d" % len(fails))
        ok = False

    base_keys = set((f[1], f[3]) for f in fails)
    for name, mutated in _mutations(sources):
        changed = any(mutated.get(k) != sources.get(k) for k in KEY_FILES)
        if not changed:
            print("自检失败：变异『%s』未能改动语料（替换没生效）" % name)
            ok = False
            continue
        mfind, _ = scan(mutated)
        mfails = [f for f in mfind if f[0] == "FAIL"]
        # 只认「基线里没有的」FAIL：否则一个基线缺陷会把所有变异都伪装成「已捕获」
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
