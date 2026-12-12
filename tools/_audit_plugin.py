#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
插件生命周期 / 启动编排 C++ 化落点守门器（#23 后半 + #24）。

## 它为什么存在

真身 `source/init.py` 有两段逻辑已成建制迁到 C++：

  * 启动编排 `_on_start_game`（第 799-806 行）
      两条 rpc → proton.init() → load_all_plugins() → start_watch()
      → engine.trigger("ModEventStartUp")
  * 插件管理 + 文件监视（第 474-698 行）
      load_plugin / unload_plugin / load_all_plugins / reload_plugin /
      reload_all_plugins / _scan_changes / _watch_loop / start_watch / stop_watch

迁移后的落点：

    Core/PluginManager.h    纯逻辑：relpath / 插件名推导 / 变更比对 / 排序（可独立编译）
    Core/PluginManager.cpp  IO 薄壳：CPython 导入·重载·注销 + 文件系统 mtime 采样 + 1.5s 轮询
    Core/GameStartup.h      纯逻辑：两条启动 rpc 的 msgpack 构造
    Core/GameStartup.cpp    IO 薄壳：发包 + 调 PluginManager + 触发用户事件
    Core/CallbackManager.cpp onStartGame 的唯一接线点
    Python/engine.cpp       get_events_info 语义修复（回调对象，非地址整数）

⚠️ 这条链路**没有任何运行时断言**：一旦有人把接线删掉、把 extra_callbacks 守卫拿掉、
   把 `__module__` 注销循环改坏、把 get_events_info 退回「地址整数」，程序照常构建、
   照常启动，只是**插件重载会留下幽灵回调 / 双份 rpc / 关掉扩展时静默丢失 start_game**。
   所以必须有静态守门器。

## 判据（全部在**剥注释后**的文本上匹配 —— 注释里满是这些标识符，不剥必假阳性）

  A. STARTUP   —— CallbackManager::onStartGame 必须 `if (GameStartup::HandleStartGame(...))`
                  接管且 return；未接管必须回退 `engine.trigger("start_game")`。
                  GameStartup.cpp 必须有 `Params::extra_callbacks` 守卫；六步落点齐备。
                  GameStartup.h 必须含两条 rpc 的字面量与固定 uuid。
  B. LIFECYCLE —— PluginManager 的 load/unload/reload/watch 落点齐备；1.5s 轮询间隔、
                  compare_exchange 幂等、PyGILState_Ensure、`__module__` 注销循环在场。
  C. ENGINE    —— engine.cpp 的 get_events_info 必须返回**回调对象**（PyList_Append
                  追加 callback）；全文不得残留 `callback_id`（回退即缺陷）。
  D. LAYERING  —— PluginManager.h / GameStartup.h 不得引 Python.h / ConnectInstance /
                  <filesystem>（分层被破坏后对照实验就编译不了，可测性随之丧失）。
  E. HARNESS   —— 对照实验四件套齐备，且变异体编译的 -I 顺序正确
                  （`-I "$MUT_DIR"` 必须排在 `-I application` 之前；顺序反了
                   阳性对照会「恒过」而毫无告警）。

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
F_GS_CPP = "Core/GameStartup.cpp"
F_GS_H = "Core/GameStartup.h"
F_PM_CPP = "Core/PluginManager.cpp"
F_PM_H = "Core/PluginManager.h"
F_ENGINE = "Python/engine.cpp"
KEY_FILES = [F_CB, F_GS_CPP, F_GS_H, F_PM_CPP, F_PM_H, F_ENGINE]
FLOOR_KEY_FILES = 5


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


def strip_shell_comments(src):
    """剥 shell 的 `#` 行注释。脚本头注释里就写着 `-I application` 的说明，
    不剥会把它当成真实调用点，位置判定随之失真。"""
    return "\n".join(line.split("#", 1)[0] for line in src.splitlines())


def mut_then_inc_order_ok(tsh):
    """判「变异体那条命令行里，-I $MUT_DIR 排在 -I application 之前」。

    ⚠ 必须在**变异命令行内部**判：脚本里另有「编译被测驱动」那条命令也含
      `-I application`，若在全文范围找，会拿它当参照点而永远判错。
    """
    lines = strip_shell_comments(tsh).splitlines()
    for idx, line in enumerate(lines):
        if "MUT_DIR" not in line or "-I" not in line:
            continue
        cmd = line                       # 收拢续行，还原完整命令
        j = idx
        while cmd.rstrip().endswith("\\") and j + 1 < len(lines):
            j += 1
            cmd += "\n" + lines[j]
        i_mut = cmd.find('"$MUT_DIR"')
        if i_mut < 0:
            i_mut = cmd.find("MUT_DIR")
        i_inc = cmd.find("-I application")
        if i_inc < 0:
            i_inc = cmd.find('"${INC_COMMON[@]}"')
        if i_mut < 0 or i_inc < 0:
            return None  # 无法判定（由调用方报 FAIL）
        return i_mut < i_inc
    return None


# ---------------------------------------------------------------- 判据

def scan(sources):
    findings = []
    stats = {"key_files_hit": 0, "checks": 0}

    for k in KEY_FILES:
        if sources.get(k):
            stats["key_files_hit"] += 1

    cb = strip_comments(sources.get(F_CB) or "")
    gs_cpp = strip_comments(sources.get(F_GS_CPP) or "")
    gs_h = strip_comments(sources.get(F_GS_H) or "")
    pm_cpp = strip_comments(sources.get(F_PM_CPP) or "")
    pm_h = strip_comments(sources.get(F_PM_H) or "")
    engine = strip_comments(sources.get(F_ENGINE) or "")

    # ---- A. 启动编排接线 ----
    stats["checks"] += 1
    _, body = extract_braced_block(cb, re.compile(r"\bvoid\s+CallbackManager::onStartGame\s*\("))
    if body is None:
        findings.append(("FAIL", F_CB, 0,
                         "找不到 CallbackManager::onStartGame 定义（启动编排接线点缺失）"))
    else:
        if not re.search(r"if\s*\(\s*GameStartup::HandleStartGame\s*\([^;{}]*\)\s*\)"
                         r"\s*\{[^{}]*return\s*;", body):
            findings.append(("FAIL", F_CB, 0,
                             "onStartGame 未 `if (GameStartup::HandleStartGame(...)) return;` "
                             "⇒ C++ 接管与 Python 派发会双份执行（重复 rpc / 重复 load_all_plugins）"))
        if not re.search(r'trigger\s*\(\s*"start_game"', body):
            findings.append(("FAIL", F_CB, 0,
                             "onStartGame 未保留 `engine.trigger(\"start_game\")` 回退 ⇒ "
                             "`--no-extra-callbacks` 时启动序列静默丢失"))
    if not re.search(r"HandleStartGame", cb):
        findings.append(("FAIL", F_CB, 0, "onStartGame 未引用 GameStartup::HandleStartGame"))

    # GameStartup.cpp 的守卫与六步落点
    stats["checks"] += 1
    if not re.search(r"!\s*Params::extra_callbacks", gs_cpp):
        findings.append(("FAIL", F_GS_CPP, 0,
                         "GameStartup.cpp 缺少 `!Params::extra_callbacks` 守卫 ⇒ "
                         "关掉原生回调时仍接管，on_text / on_command_output 会静默消失"))
    for fn in ("BuildAddonsReady", "BuildSyncUsingMod"):
        if not re.search(r"\b%s\s*\(" % fn, gs_cpp):
            findings.append(("FAIL", F_GS_CPP, 0,
                             "GameStartup.cpp 未发送 %s() 构造的启动 rpc" % fn))
    # 装载与监视：工程把两步合成了 `LoadAllPluginsAsync`（后台线程里先 LoadAllPlugins
    # 再 StartWatch，见 PluginManager.cpp），所以这里按「调用链存在」判，不强求两个名字
    # 都出现在 GameStartup.cpp —— 那会把合法重构判成丢步骤。
    if not re.search(r"PluginManager::LoadAllPlugins(?:Async)?\s*\(", gs_cpp):
        findings.append(("FAIL", F_GS_CPP, 0, "GameStartup.cpp 缺少第 N 步 load_all_plugins()"))
    pm_cpp = read("Core/PluginManager.cpp") or ""
    if not (re.search(r"PluginManager::StartWatch\s*\(", gs_cpp)
            or re.search(r"\bStartWatch\s*\(\s*\)\s*;", pm_cpp)):
        findings.append(("FAIL", F_GS_CPP, 0, "GameStartup.cpp 缺少第 N 步 start_watch()"))
    if not re.search(r'trigger\s*\(\s*"ModEventStartUp"', gs_cpp):
        findings.append(("FAIL", F_GS_CPP, 0,
                         'GameStartup.cpp 未 `trigger("ModEventStartUp")` —— 用户事件丢失'))

    # GameStartup.h 的两条 rpc 字面量
    stats["checks"] += 1
    for lit in ('"e"', '"SyncUsingMod"',
                '"c18e65aa-7b21-4637-9b63-8ad63622ef01"'):
        if lit not in gs_h:
            findings.append(("FAIL", F_GS_H, 0,
                             "GameStartup.h 缺少启动 rpc 字面量 %s" % lit))
    for fn in ("BuildAddonsReady", "BuildSyncUsingMod"):
        if not re.search(r"\b%s\s*\(" % fn, gs_h):
            findings.append(("FAIL", F_GS_H, 0, "GameStartup.h 缺少 %s()" % fn))

    # ---- B. 插件生命周期落点 ----
    stats["checks"] += 1
    # 这些函数都定义在 `namespace PluginManager {` 内（不带限定前缀），
    # 用返回类型 + 名字匹配**定义**而非调用。
    for fn in ("LoadPlugin", "UnloadPlugin", "LoadAllPlugins", "ReloadPlugin",
               "ReloadAllPlugins", "StartWatch", "StopWatch"):
        if not re.search(r"\b(?:bool|void)\s+%s\s*\(" % fn, pm_cpp):
            findings.append(("FAIL", F_PM_CPP, 0,
                             "PluginManager.cpp 缺少 %s() 定义（生命周期落点缺失）" % fn))
    if not re.search(r"kWatcherIntervalMs\s*=\s*1500\b", pm_cpp):
        findings.append(("FAIL", F_PM_CPP, 0,
                         "文件监视轮询间隔不是 1500ms（真身 `_time.sleep(1.5)`）"))
    if not re.search(r"compare_exchange_strong", pm_cpp):
        findings.append(("FAIL", F_PM_CPP, 0,
                         "StartWatch 未做 compare_exchange 幂等 ⇒ 重复 start 会起多个监视线程"))
    # ⚠ 判据不能只认裸 `PyGILState_Ensure` 字面量：本工程把它封在 RAII 守卫里
    #   （application/Core/GilGuard.h:48 `m_state = PyGILState_Ensure();`），业务侧
    #   写的是 `GilGuard gil;`。只认字面量 ⇒ 恒假 FAIL（第 99 轮实证）。
    if not re.search(r"PyGILState_Ensure|\bGilGuard\b", pm_cpp):
        findings.append(("FAIL", F_PM_CPP, 0,
                         "监视线程未取 GIL（PyGILState_Ensure / GilGuard 均无）"
                         " ⇒ 后台调 CPython API 会崩"))

    # ⚠ 闪退回归守卫（第 89 轮续 6 实测）：真身这些入口都跑在 **Python 栈**上（天然持 GIL），
    #    迁到 C++ 后调用方换成了不持锁的本地线程 —— `onStartGame`（网络回调线程）与
    #    `HostMain --do_main reload`（main 线程）。函数体首行少了 GilGuard，就会在
    #    `PyImport_ImportModule` 处命中 `PyThreadState_GET()`（tstate == NULL）而崩溃。
    stats["checks"] += 1
    # ⚠ 判据要认三种现实形态，逐条都有实证：
    #   ① 守卫可能在**前几行**而非严格首行（LoadPluginAt 的 `const auto tBegin` 在
    #      GilGuard 之前，纯计时语句，不触 PyObject）；
    #   ② 入口可能只是**一行委托**（LoadPlugin → LoadPluginAt），守卫下沉一层；
    #   ③ 有的入口**根本不触 PyObject**（StartWatch 只做 compare_exchange + 建线程
    #      + notify_all），要求它取 GIL 是把守卫过度约束成噪声。
    #   旧判据只看「函数体首行」⇒ 三条同时假 FAIL（第 99 轮实证）。
    PY_TOUCH = re.compile(
        r"\bPy[A-Z_]\w*\s*\("
        r"|PythonEventEngine"
        r"|CallCompatPluginEvent|CallCompatPluginLoading|CallCompatResetAll"
        r"|CallPluginUninit|UnregisterModuleCallbacks|CallEngineNoArg|CallFop"
        r"|ReloadPlugin\s*\(|ReloadAllPlugins\s*\(|LoadPluginAt\s*\(")
    for fn in ("LoadPlugin", "LoadPluginAt", "UnloadPlugin", "LoadAllPlugins",
               "ReloadPlugin", "ReloadAllPlugins", "StartWatch"):
        _, body = extract_braced_block(
            pm_cpp, re.compile(r"\b(?:bool|void)\s+%s\s*\(" % fn))
        if body is None:
            continue  # 定义缺失已由上面判据报出，避免重复刷屏
        # body 含签名行与花括号 ⇒ 取第一个 `{` 之后的内容（注释已被剥）
        after = body.split("{", 1)[1] if "{" in body else ""
        # 去掉收尾的 `}`，只留真正的语句行
        lines = [ln.strip() for ln in after.splitlines() if ln.strip() and ln.strip() != "}"]
        # ② 纯委托：函数体只有「算路径 + return 被委托方」这种形态，守卫在下沉的那一层
        #   （LoadPluginAt 已单独列入受检名单，此处不重复判）。
        if len(lines) <= 2 and re.search(r"return\s+\w+\s*\(", "\n".join(lines)):
            continue
        # ③ 函数体不触任何 Python API ⇒ 本就不需要 GIL
        if not PY_TOUCH.search(after):
            continue
        # ① 守卫出现在前 5 个非空行内即算（允许纯计时/纯 FS 前置语句）
        head = "\n".join(lines[:5])
        if "GilGuard" not in head and "PyGILState_Ensure" not in head:
            findings.append(("FAIL", F_PM_CPP, 0,
                             "%s() 前 5 行内缺 GIL 守卫 ⇒ 从非 Python 线程进入会崩" % fn))
    if '"__module__"' not in pm_cpp:
        findings.append(("FAIL", F_PM_CPP, 0,
                         "注销循环缺少 `__module__` 归属判定（真身 unload_plugin 口径）"))
    if not re.search(r'CallMethod\s*\(\s*eng\s*,\s*"unregister"', pm_cpp):
        findings.append(("FAIL", F_PM_CPP, 0,
                         "注销循环未调用 engine.unregister ⇒ 卸载插件留下幽灵回调"))
    if not re.search(r'"get_events_info"', pm_cpp):
        findings.append(("FAIL", F_PM_CPP, 0,
                         "注销循环未取 engine.get_events_info()（回调归属来源缺失）"))

    # 纯逻辑层落点
    stats["checks"] += 1
    for fn in ("FileToPlugin", "RelPath", "DiffChanged", "SortNames"):
        if not re.search(r"\b%s\s*\(" % fn, pm_h):
            findings.append(("FAIL", F_PM_H, 0,
                             "PluginManager.h 纯逻辑层缺少 %s()（对照实验的被测面缺失）" % fn))

    # ---- C. engine.get_events_info 语义修复 ----
    stats["checks"] += 1
    _, ebody = extract_braced_block(
        engine, re.compile(r"\bengine_get_events_info\s*\("))
    if ebody is None:
        findings.append(("FAIL", F_ENGINE, 0, "找不到 engine_get_events_info 定义"))
    elif not re.search(r"PyList_Append\s*\(\s*handler_list\s*,\s*callback\s*\)", ebody):
        findings.append(("FAIL", F_ENGINE, 0,
                         "get_events_info 未把**回调对象**追加进 list ⇒ 返回的不是回调，"
                         "真身 unload_plugin 的 `cb.__module__` 恒 None、插件重载留幽灵回调"))
    if "callback_id" in engine:
        findings.append(("FAIL", F_ENGINE, 0,
                         "engine.cpp 残留 `callback_id`（地址整数口径的回退缺陷）"))

    # ---- D. 分层（纯逻辑层不得引入 Python / ConnectInstance / 文件系统）----
    stats["checks"] += 1
    for f, txt, whys in (
        (F_PM_H, pm_h, ((r'#\s*include\s*[<"]Python\.h[>"]', "引入了 Python.h"),
                        (r"\bConnectInstance\b", "引用了 ConnectInstance"),
                        (r"#\s*include\s*<filesystem>", "引入了 <filesystem>"))),
        (F_GS_H, gs_h, ((r'#\s*include\s*[<"]Python\.h[>"]', "引入了 Python.h"),
                        (r'#\s*include\s*"ConnectInstance\.h"', "引入了 ConnectInstance.h"),
                        (r'#\s*include\s*"engine_wrapper\.h"', "引入了 engine_wrapper.h"),
                        (r"#\s*include\s*<filesystem>", "引入了 <filesystem>"))),
    ):
        for bad, why in whys:
            if re.search(bad, txt):
                findings.append(("FAIL", f, 0,
                                 "%s %s —— 分层被破坏，对照实验将无法独立编译"
                                 % (f.split("/")[-1], why)))

    # ---- E. 对照实验齐备 + 变异 -I 顺序 ----
    stats["checks"] += 1
    for fn in ("plugin_equiv_test.sh", "plugin_equiv_check.cpp", "_gen_plugin_cases.py",
               "_plugin_cases.inc"):
        if read_tool(fn) is None:
            findings.append(("FAIL", "tools/" + fn, 0, "对照实验文件缺失"))
    tsh = read_tool("plugin_equiv_test.sh") or ""
    if tsh:
        ord_ok = mut_then_inc_order_ok(tsh)
        if ord_ok is None:
            findings.append(("FAIL", "tools/plugin_equiv_test.sh", 0,
                             "无法判定 -I \"$MUT_DIR\" 与 -I application 的先后（脚本结构变了？）"))
        elif not ord_ok:
            findings.append(("FAIL", "tools/plugin_equiv_test.sh", 0,
                             "变异体编译未把 -I \"$MUT_DIR\" 排在 -I application 之前 ⇒ "
                             "阳性对照会恒过（第 88 轮踩过的坑）"))
        if not re.search(r"cmp\s+-s\s+application/Core/PluginManager\.h", tsh):
            findings.append(("FAIL", "tools/plugin_equiv_test.sh", 0,
                             "阳性对照缺少『cmp 证明变异副本确与真身不同』这一条"))

    return findings, stats


# ---------------------------------------------------------------- 变异（阳性对照）

def _mutations(sources):
    def with_(k, t):
        s = dict(sources); s[k] = t; return s

    cb = sources.get(F_CB) or ""
    gs_cpp = sources.get(F_GS_CPP) or ""
    gs_h = sources.get(F_GS_H) or ""
    pm_cpp = sources.get(F_PM_CPP) or ""
    pm_h = sources.get(F_PM_H) or ""
    engine = sources.get(F_ENGINE) or ""
    muts = []

    # A1 去掉接管（改成恒 false 分支）
    muts.append(("A1 onStartGame 接管被短路",
                 with_(F_CB, cb.replace("if (GameStartup::HandleStartGame(m_session))",
                                        "if (false)", 1))))
    # A2 去掉 extra_callbacks 守卫
    muts.append(("A2 GameStartup 去掉 extra_callbacks 守卫",
                 with_(F_GS_CPP, gs_cpp.replace("if (!Params::UseCpp() || !Params::extra_callbacks)",
                                                "if (false)", 1))))
    # A3 改 uuid
    muts.append(("A3 GameStartup.h 改固定 uuid",
                 with_(F_GS_H, gs_h.replace(
                     "c18e65aa-7b21-4637-9b63-8ad63622ef01",
                     "c18e65aa-7b21-4637-9b63-8ad63622ef02"))))
    # A4 去掉 ModEventStartUp
    muts.append(("A4 去掉 ModEventStartUp 触发",
                 with_(F_GS_CPP, gs_cpp.replace('trigger("ModEventStartUp")',
                                                'trigger("ModEventStartUpX")'))))

    # B1 改轮询间隔
    muts.append(("B1 轮询间隔 1500 -> 1000",
                 with_(F_PM_CPP, pm_cpp.replace("kWatcherIntervalMs = 1500",
                                                "kWatcherIntervalMs = 1000"))))
    # B2 去掉 __module__ 归属判定
    muts.append(("B2 注销循环去掉 __module__",
                 with_(F_PM_CPP, pm_cpp.replace('"__module__"', '"__module_x__"'))))
    # B3 去掉 get_events_info 取用
    muts.append(("B3 注销循环不取 get_events_info",
                 with_(F_PM_CPP, pm_cpp.replace('"get_events_info"',
                                                '"get_events_info_x"'))))
    # B4 纯逻辑层改名
    muts.append(("B4 PluginManager.h 的 FileToPlugin 改名",
                 with_(F_PM_H, pm_h.replace("FileToPlugin", "FileToPluginX"))))
    # B5 去掉 GIL 守卫（闪退根因回归）—— 真实串见 application/Core/PluginManager.cpp:668
    # ⚠ 变异的锚点必须落在**剥注释后**的形态上（pm_cpp 已过 strip_comments，行尾
    #   `// ...` 已被截掉），否则替换串恒 0 命中，改错目标造成假逃逸。
    muts.append(("B5 LoadAllPlugins 去掉 GilGuard",
                 with_(F_PM_CPP, pm_cpp.replace(
                     "bool LoadAllPlugins() {\n    GilGuard gil;",
                     "bool LoadAllPlugins() {"))))
    # B6 守卫下沉后 LoadPluginAt 才是真入口：撤掉它的 GilGuard 必须转红
    muts.append(("B6 LoadPluginAt 去掉 GilGuard",
                 with_(F_PM_CPP, pm_cpp.replace(
                     "    const auto tBegin = std::chrono::steady_clock::now();\n    GilGuard gil;",
                     "    const auto tBegin = std::chrono::steady_clock::now();"))))

    # C1 退回地址整数
    muts.append(("C1 get_events_info 退回地址整数",
                 with_(F_ENGINE, engine.replace(
                     "PyList_Append(handler_list, callback)",
                     "PyList_Append(handler_list, PyLong_FromVoidPtr(callback))", 1))))
    # C2 残留 callback_id
    muts.append(("C2 engine.cpp 残留 callback_id",
                 with_(F_ENGINE, engine.replace("static PyObject* engine_get_events_info",
                                                "int callback_id = 0;\nstatic PyObject* engine_get_events_info", 1))))

    # D1/D2 分层破坏
    muts.append(("D1 PluginManager.h 塞 Python.h",
                 with_(F_PM_H, pm_h.replace("#include <string>",
                                           "#include <string>\n#include <Python.h>", 1))))
    muts.append(("D2 GameStartup.h 塞 ConnectInstance.h",
                 with_(F_GS_H, gs_h.replace('#include "MsgPackCompat.h"',
                                            '#include "MsgPackCompat.h"\n#include "ConnectInstance.h"', 1))))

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
        print("插件生命周期/启动编排一致性: FAIL=%d WARN=%d" % (len(fails), len(warns)))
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
