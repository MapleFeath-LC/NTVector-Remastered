# -*- coding: utf-8 -*-
"""崩溃面 / 跨平台加固审计：把本轮（及上轮已落盘）的防闪退改动钉死，
防止后续重构静默拆断。

背景
----
用户要求「最后检查优化，不会有崩溃；闪退问题。检查跨平台兼容问题
（Android Termux / Linux / Windows）」。本轮 + 上轮共落盘 12 处加固，
全部是「编译照过、坏了也不吭声」的失效模式（项目方法论 ⑦b / ⑨b）：

判据清单（A–M）
---------------
  A. MSGPACK_DEPTH —— MsgPackReader::skip() 递归深度上限四件套（上轮落盘）：
       A1 kMaxMsgpackDepth=64 定义；A2 skip 带深度参数；
       A3 depth>kMaxMsgpackDepth 检查；A4 递归点传 depth+1。
       动态行为由 tools/msgpack_depth_test.{cpp,sh} 对照实验验证。
  B. SUBCHUNK_BOUNDS —— SubChunkClient 的 u32le() 必须自带边界检查
       （B1：off+4>n 置 off=n 返回 0），外层最小长度 avail(9)（B2）。
  C. QUIT_HOOK_LOCK —— m_quitGameHandel 跨线程（收包线程注册 vs Python
       线程读）必须走叶子锁：C1 m_quitHookMutex 成员；C2/C3 setter 与
       takeQuitGameHandle 带 lock_guard；C4 quitGame 体内调用
       takeQuitGameHandle()（>=2 处）；C5 quitGame 体内不得再裸读
       m_quitGameHandel（回潮检测）。
  D. CALLCONV_EMPTY —— ida_macros.h 非 MSVC 分支的 __cdecl/__stdcall/
       __fastcall/__thiscall 必须为空定义；不得回退 __attribute__((cdecl))
       （aarch64 是 unknown attribute、x86-64 上 stdcall/fastcall 触发
       -Wattributes）。
  E. NO_UTF8TOGBK —— CallbackManager.cpp 不得调用 utf8ToGbk：控制台在
       启动时已切 CP_UTF8（application.cpp SetConsoleOutputCP），
       再转 GBK = 双重编码乱码。注释里提及不算（判据落在 strip 后代码上）。
  F. PRAGMA_GUARDED —— 我方源码（排除 include/ 等第三方目录）里每一条
       #pragma warning 必须在 _MSC_VER 守卫内，否则 GCC/Clang 全量编译
       时刷 -Wunknown-pragmas。
  G. DEAD_FILE_REVIVED —— 第 72 轮删除的 4 个死文件不得复活，且
       application/CMakeLists.txt 的**代码行**不得再引用它们。
       （上一轮本判据是「CMakeLists 必须 EXCLUDE NeoLib_test.cpp」；该 TU 连同
        InventoryPackets 死文件组已于第 72 轮删除 ⇒ 判据反转为「不得再出现」。
        G1 = 4 个已删路径的存在性；G2 = CMakeLists 非注释行不含 NeoLib_test /
        InventoryPackets。注释里提及不算 —— 判据落在 strip 后代码上。）
  H. PKT_BOUNDS64 —— pkt_module.cpp 的 CHECK_BOUNDS 必须用 (Py_ssize_t)
       提升 + (need)<0 检查；int 域相加的旧形态（off+need 可回绕成负绕过
       检查）不得回潮。
  I. STO_GUARDED —— application/ 我方源码里每处 std::sto* 调用向上 8 行内
       且中间无块结束（'}'）阻隔处必须有 try。启动参数 / 插件 URL /
       登录链的非法数字否则会以未捕获异常 terminate（闪退）。
  K. HANDLER_FLAG —— PythonWrapperCallback.h 的无监听者短路标志
       m_hasAnyHandler 必须：K1 是 std::atomic<bool> 且初值 false；
       K2 清空侧（store(false)）只出现在持写锁的函数体内（否则与读侧竞争）；
       K3 读侧 store/load 都用 memory_order_relaxed（标志不用于同步其它数据）。
  L. INPUT_SNAPSHOT —— LocalPlayer 的 snapshotInputAndRemove **合并入口**必须
       一次加锁内既拷贝快照又 erase（L1 成员锁；L2 拷贝在 erase 之前 ——
       顺序反了会漏掉被删的那个值，语义与旧 snapshotInput()+removeInput() 不等价）。
  M. ENSURE_ENTITY —— NeoEnsureEntity 必须四件套（M1 声明 / M2 定义 /
       M3 调用点 —— 上轮 py_neolib 从「无条件 SetLocalPlayer*」改为
       「已存在则复用」靠它；M4 命名不是 NeoAddEntity 之类未接线的新名）。

  —— 第 90 轮新增（全局防闪退 + 实现通道）——
  N. CRASHGUARD —— 全局崩溃捕获（Core/CrashGuard.{h,cpp}）：
       N1 Windows 侧装 SetUnhandledExceptionFilter；N2 Windows 侧写 minidump；
       N3 POSIX 侧装 sigaction；N4 两侧都装 std::set_terminate；
       N5 信号路径不得依赖 std::string/printf（判据落在「OnFatalSignal 体内」）；
       N6 application.cpp 有 CrashGuard::Install 调用点；
       N7 CrashGuard.{h,cpp} 分层纯净（不得 include Logger.h / Python.h）；
       N8 对照三件套齐备且 `-I "$MUT_DIR"` 排在 `-I "$ROOT/application"` 之前。
  O. IMPL_SWITCH —— `--impl=cpp|python` 实现通道：
       O1 StartupParams.h 有 enum class ImplMode + UseCpp()；
       O2 StartupParams.cpp 默认 Cpp；
       O3 application.cpp 里 `Params::extra_callbacks =` **只有一个赋值点**
          （解析收口），且该点在 ImplSwitchLogic::Resolve 之后 ——
          钉死「谁生效取决于参数顺序」这类漂移；
       O4 GameStartup.cpp / HostMain.cpp 都判 Params::UseCpp()；
       O5 Core/ImplSwitch.h 分层纯净（不得 include 工程内头文件）；
       O6 对照三件套齐备 + MUT 顺序；
       O7 PythonRuntime.cpp 的 init 加载点**唯一且受守卫**：
          `PyRun_SimpleString("import init")` 恰好 1 处，且落在
          LoadPythonLauncher() 体内 —— 该体内必须判
          ImplSwitchLogic::PythonLauncherNeeded(...) 并有跳过分支；
          MCP / source 两条分支都必须调用它。
          意义：默认（--impl=cpp + extra_callbacks）时 C++ 完全自理启动编排，
          不再加载 Python 真身启动器 ⇒ **不再要求部署里有 source/init.py**
          （第 95 轮）。散落的裸 import init 会让这条契约各处漂移。
  P. TOPLEVEL_GUARD —— main 顶层兜底：
       P1 有 static int VectorMain( 且 int main( 调用它；
       P2 main 内 try 包住 VectorMain，且 std::exception 与 ... 两个 catch 都
          走 CrashGuard::ReportFatal；
       P3 ApplyCrashOptions 同时处理 --no-crash-guard 与 --crash-log；
       P4 VectorMain **末尾必须是 return（或 [[noreturn]] 调用）** ——
          它从 `main` 拆出来后，「落到函数尾」不再是隐式 return 0 而是 UB，
          MSVC 报 C4715。
          ⚠⚠ **C4715 在 `/Zs`（syntax_check.sh 用的仅语法模式）下根本不产生** ——
          实测：/Zs 探针 0 条、/c 真编译 1 条（第 91 轮）。所以这类「函数尾」
          缺陷**只能靠真实编译或 MSBuild 暴露**，静态判据必须钉住（见册 02）。

  J. FLOOR —— 真实文件命中数下限（0 问题须先证明检查器真看了东西）。

  —— 第 93 轮新增（--logger 的日志等级）——
  Q. LOG_LEVEL —— `--logger[=all|error]` 的等级维度：
       Q1 Core/LogLevelLogic.h 齐备（enum class Level{All,ErrorOnly} +
          ParseLevel / ShouldEmit / Describe）；
       Q2 该层**零依赖**（不得 include 工程内头文件，要能独立对照编译）；
       Q3 **kErrorBit 必须 == Logger.h 的 LOG_ERROR 位** —— 跨文件机械比对两边
          字面量（本层刻意不 include Logger.h，只能靠判据钉住一致性）；
       Q4 StartupParams.h 有 static LogLevelLogic::Level logLevel，
          StartupParams.cpp 默认 **All**（必须 = 加等级之前的既有行为）；
       Q5 Logger 的等级闸门落在**全部五个入口**：isEnabled（LOG 宏走这里）/
          log 模板 / log_(char*) / log_(std::string&) / logv —— 漏一个就有
          一类输出绕过 --logger=error；
       Q5b ShouldEmit 体内必须同时出现 `Level::All` 与 `kErrorBit` 两侧判据
          （只写一边 = 等级形同虚设）；
       Q6 application.cpp：解析 `--logger=` 取值、裸 `--logger` 与带值走**同一**
          ApplyLoggerOption（>=3 处：定义 1 + 调用 2）、收口处
          `setLevel(Params::logLevel)` **恰好 1 处**、`Params::logLevel` 赋值点
          **恰好 1 处**（等级唯一权威，防散落赋值）；
       Q7 对照三件套齐备 + MUT 顺序；
       Q8 根 shim application/LogLevelLogic.h 存在（MSVC INCLUDE 无子目录）。
       Q9 【第 98 轮，VERBOSE 独立维度】逐包/高频日志默认关闭且不被 initialize() 冲开：
          Q9a LOG_DEFAULT_ENABLED_CATEGORIES 排除 LOG_VERBOSE；
          Q9b initialize 默认参数 = 该宏（曾误用裸 0xFFFFFFFF 把 VERBOSE 又打开）；
          Q9c initialize 实现剥离 LOG_VERBOSE 且按 verboseEnabled_ 回填；
          Q9d Logger 有 setVerbose/verboseEnabled_；Q9e Params::logVerbose 默认 false；
          Q9f application.cpp 解析 --verbose + setVerbose 收口恰好 1 + 赋值恰好 1。

用法：
    python tools/_audit_crash.py              # 扫真实源码
    python tools/_audit_crash.py --selftest   # 阳性对照（撤掉支持必须转 FAIL）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

AI_RESP_H   = "Python/py_tooldelta_ai_resp.h"
SUBCHUNK_H  = "Packets/SubChunkClient.h"
SUBCHUNK_CPP= "Packets/SubChunkClient.cpp"
CLIENT_H    = "Core/ClientInstance.h"
CLIENT_CPP  = "Core/ClientInstance.cpp"
IDA_MACROS  = "Core/ida_macros.h"
CALLBACK_CPP= "Core/CallbackManager.cpp"
CMAKELISTS  = "CMakeLists.txt"
PKT_MODULE  = "Packets/pkt_module.cpp"
LOGINAUTH_H = "Core/LoginAuth.h"
APP_CPP     = "application.cpp"
WRAPPER_H   = "Python/PythonEasyUtilsWrapper.h"
HANDLER_H   = "Python/PythonWrapperCallback.h"
LOCALPLAYER_H = "Core/LocalPlayer.h"
NEOLIB_H    = "Core/NeoLib.h"
NEOLIB_CPP  = "Core/NeoLib.cpp"
PY_NEOLIB   = "Python/py_neolib.cpp"

# 第 90 轮：全局崩溃捕获 + 实现通道
CG_H          = "Core/CrashGuard.h"
CG_CPP        = "Core/CrashGuard.cpp"
IMPL_H        = "Core/ImplSwitch.h"
SP_H          = "Core/StartupParams.h"
SP_CPP        = "Core/StartupParams.cpp"
GAMESTART_CPP = "Core/GameStartup.cpp"
HOSTMAIN_CPP  = "Core/HostMain.cpp"
MCPRPC_CPP    = "Core/McpRpcHandler.cpp"

# 第 95 轮：Python 真身启动器（init）的加载点
PY_RUNTIME_CPP = "Python/PythonRuntime.cpp"

# 第 93 轮：--logger 的日志等级
LL_H          = "Core/LogLevelLogic.h"
LL_SHIM       = "LogLevelLogic.h"
LOGGER_H      = "Core/Logger.h"
LOGGER_CPP    = "Core/Logger.cpp"

# --impl=python 必须让这些「C++ 接管点」整体退让（每个都有 Python 真身对应物）。
IMPL_GATED = (
    (GAMESTART_CPP, "GameStartup.cpp"),
    (HOSTMAIN_CPP,  "HostMain.cpp"),
    (MCPRPC_CPP,    "McpRpcHandler.cpp"),
)

# 对照实验三件套（相对 tools/）
TOOL_FILES = {
    "crash_guard":  ("crash_guard_test.sh", "crash_guard_check.cpp"),
    "impl_switch":  ("impl_switch_equiv_test.sh", "impl_switch_check.cpp"),
    "log_level":    ("log_level_equiv_test.sh", "log_level_check.cpp"),
}
# 各对照实验脚本里「变异版源文件」相对 tools/ 的位置（存在性判据）
TOOL_MUT_SRC = {
    "crash_guard":  "application/Core/CrashGuard.cpp",
    "impl_switch":  "application/Core/ImplSwitch.h",
    "log_level":    "application/Core/LogLevelLogic.h",
}

# F / I 扫描时排除的目录段（第三方 / 构建产物）
EXCLUDE_DIRS = ("include", "out", "build", ".vs", "x64", "Program")

_OVERRIDE = {}


def read(rel):
    if rel in _OVERRIDE:
        return _OVERRIDE[rel]
    p = os.path.join(APP, rel.replace("/", os.sep))
    if not os.path.exists(p):
        return ""
    with io.open(p, "r", encoding="utf-8-sig", errors="replace") as f:
        return f.read()


def strip_comments(src):
    """剥掉 // 与 /* */ 注释，保留行结构（行号可对齐）。"""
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


def _brace_body(src, open_brace_idx):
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


def _func_body(src, sig_regex):
    """按签名正则抓函数体（strip 后的文本）。"""
    m = re.search(sig_regex, src)
    if not m:
        return None
    b = src.find("{", m.end())
    if b < 0:
        return None
    return _brace_body(src, b)


def _ours_files():
    """枚举我方源码文件（application/ 排除第三方与构建目录）。"""
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if fn.endswith((".cpp", ".h", ".c")):
                yield os.path.join(dirpath, fn)


# ---------------------- tools/ 侧读取（对照实验三件套判据用） ----------------------
def read_tool(name):
    p = os.path.join(ROOT, "tools", name)
    if not os.path.exists(p):
        return ""
    with io.open(p, "r", encoding="utf-8-sig", errors="replace") as f:
        return f.read()


def exists_tool(name):
    return os.path.exists(os.path.join(ROOT, "tools", name))


def _strip_shell_comments(text):
    out = []
    for ln in text.split("\n"):
        i = ln.find("#")
        out.append(ln[:i] if i >= 0 else ln)
    return "\n".join(out)


def mut_before_include_ok(tool_name):
    """判「含 $MUT_DIR 的那条编译命令里，-I $MUT_DIR 排在 -I $ROOT/application 之前」。

    ⚠ 两个坑（第 89 轮踩过）：
      ① 必须在**剥掉 shell 注释**之后判 —— 脚本头注释里常写着「-I $MUT_DIR 要排在
         -I application 之前」，全文查找会拿注释当参照点；
      ② 必须在**同一条命令内部**判（先收拢续行），否则会拿「编译被测驱动」那条
         命令里的 -I application 与另一条命令里的 $MUT_DIR 比位置。
    返回 True/False/None（None = 无法判定）。
    """
    code = _strip_shell_comments(read_tool(tool_name)).replace("\\\n", " ")
    for cmd in code.split("\n"):
        if "MUT_DIR" not in cmd or "-I" not in cmd:
            continue
        i_mut = cmd.find("$MUT_DIR")
        i_app = cmd.find("$ROOT/application")
        if i_mut < 0 or i_app < 0:
            continue
        return i_mut < i_app
    return None


class Checker:
    def __init__(self):
        self.fails = []
        self.warns = []
        self.hits = 0

    def fail(self, tag, msg):
        self.fails.append("[FAIL][%s] %s" % (tag, msg))

    def ok(self, n=1):
        self.hits += n

    # ---- A. MsgPackReader 深度上限 ----
    def check_A(self):
        h = strip_comments(read(AI_RESP_H))
        if re.search(r"constexpr\s+uint32_t\s+kMaxMsgpackDepth\s*=\s*64\s*;", h):
            self.ok()
        else:
            self.fail("MSGPACK_DEPTH", "py_tooldelta_ai_resp.h 缺 kMaxMsgpackDepth=64 定义")
        if re.search(r"bool\s+skip\s*\(\s*uint32_t\s+depth\s*=\s*0\s*\)", h):
            self.ok()
        else:
            self.fail("MSGPACK_DEPTH", "skip() 签名缺深度参数（无上限递归可打爆栈）")
        if re.search(r"depth\s*>\s*kMaxMsgpackDepth\s*\)", h):
            self.ok()
        else:
            self.fail("MSGPACK_DEPTH", "skip() 缺 depth>kMaxMsgpackDepth 检查")
        if re.search(r"skip\s*\(\s*depth\s*\+\s*1\s*\)", h):
            self.ok()
        else:
            self.fail("MSGPACK_DEPTH", "递归点未传 depth+1（上限形同虚设）")

    # ---- B. SubChunkClient 边界 ----
    def check_B(self):
        h = strip_comments(read(SUBCHUNK_H))
        body = _func_body(h, r"uint32_t\s+u32le\s*\(\s*\)")
        if body is None:
            self.fail("SUBCHUNK_BOUNDS", "SubChunkClient.h 找不到 u32le 定义")
        else:
            if re.search(r"if\s*\(\s*off\s*\+\s*4\s*>\s*n\s*\)", body) and \
               re.search(r"off\s*=\s*n\s*;\s*return\s*0\s*;", body):
                self.ok()
            else:
                self.fail("SUBCHUNK_BOUNDS",
                          "u32le() 缺边界检查（畸形 ID=174 包可越界读 4 字节）")
        cpp = strip_comments(read(SUBCHUNK_CPP))
        if re.search(r"avail\s*\(\s*9\s*\)", cpp):
            self.ok()
        else:
            self.fail("SUBCHUNK_BOUNDS",
                      "SubChunkClient.cpp 缺 avail(9)（外层最小长度未算入 u32le 的 4 字节）")

    # ---- C. quitGame 钩子锁 ----
    def check_C(self):
        h = strip_comments(read(CLIENT_H))
        cpp = strip_comments(read(CLIENT_CPP))

        if re.search(r"std::mutex\s+m_quitHookMutex\s*;", h):
            self.ok()
        else:
            self.fail("QUIT_HOOK_LOCK", "ClientInstance.h 缺 m_quitHookMutex 成员")
        setter = _func_body(h, r"void\s+SetQuitGameHandle\s*\(")
        if setter and re.search(r"lock_guard\s*<\s*std::mutex\s*>\s*\w+\s*\(\s*m_quitHookMutex\s*\)", setter):
            self.ok()
        else:
            self.fail("QUIT_HOOK_LOCK", "SetQuitGameHandle 未持 m_quitHookMutex（注册侧无锁）")
        taker = _func_body(h, r"std::function\s*<[^>]*>\s+takeQuitGameHandle\s*\(")
        if taker and re.search(r"lock_guard\s*<\s*std::mutex\s*>\s*\w+\s*\(\s*m_quitHookMutex\s*\)", taker):
            self.ok()
        else:
            self.fail("QUIT_HOOK_LOCK", "takeQuitGameHandle 缺失或未持锁（读侧无锁）")

        body = _func_body(cpp, r"bool\s+ClientInstance::quitGame\s*\(")
        if body is None:
            self.fail("QUIT_HOOK_LOCK", "找不到 quitGame 定义")
            return
        n_take = len(re.findall(r"takeQuitGameHandle\s*\(\s*\)", body))
        if n_take >= 2:
            self.ok()
        else:
            self.fail("QUIT_HOOK_LOCK",
                      "quitGame 内 takeQuitGameHandle() 调用仅 %d 处（应 2：未连接分支+正常分支）" % n_take)
        if re.search(r"=\s*m_quitGameHandel\s*;", body):
            self.fail("QUIT_HOOK_LOCK",
                      "quitGame 内出现裸读 m_quitGameHandel（数据竞争回潮，应走 takeQuitGameHandle）")
        else:
            self.ok()

    # ---- D. 调用约定宏空定义 ----
    def check_D(self):
        src = strip_comments(read(IDA_MACROS))
        m = re.search(r"#ifdef\s+_MSC_VER(.*?)#else(.*?)#endif", src, re.S)
        if not m:
            self.fail("CALLCONV_EMPTY", "ida_macros.h 调用约定宏的 MSVC/非 MSVC 分支结构不完整")
            return
        gcc_branch = m.group(2)
        for name in ("__cdecl", "__stdcall", "__fastcall", "__thiscall"):
            if re.search(r"#define\s+%s\s*$" % name, gcc_branch, re.M):
                self.ok()
            else:
                self.fail("CALLCONV_EMPTY",
                          "非 MSVC 分支 %s 不是空定义（GCC 属性写法在 aarch64/64 位有警告）" % name)
        if re.search(r"__attribute__\s*\(\s*\(\s*(cdecl|stdcall|fastcall|thiscall)", gcc_branch):
            self.fail("CALLCONV_EMPTY", "非 MSVC 分支回潮出现 __attribute__ 写法")

    # ---- E. utf8ToGbk 禁用 ----
    def check_E(self):
        cpp = strip_comments(read(CALLBACK_CPP))
        if re.search(r"utf8ToGbk\s*\(", cpp):
            self.fail("NO_UTF8TOGBK",
                      "CallbackManager.cpp 调用 utf8ToGbk（控制台已 CP_UTF8，双重编码乱码）")
        else:
            self.ok()

    # ---- F. pragma warning 守卫（全库动态扫描） ----
    def check_F(self):
        for path in _ours_files():
            rel = os.path.relpath(path, APP).replace(os.sep, "/")
            if rel in _OVERRIDE:
                src = _OVERRIDE[rel]
            else:
                with io.open(path, "r", encoding="utf-8-sig", errors="replace") as f:
                    src = f.read()
            stripped = strip_comments(src)
            lines = stripped.split("\n")
            stack = []   # 每项: 'msvc' | 'msvc-else' | 'other' | 'other-else'
            for ln in lines:
                s = ln.strip()
                if re.match(r"#\s*if(def)?\b", s):
                    if "_MSC_VER" in s or "MSVC" in s:
                        stack.append("msvc")
                    else:
                        stack.append("other")
                elif re.match(r"#\s*else\b", s):
                    if stack:
                        stack[-1] = stack[-1] + "-else"
                elif re.match(r"#\s*endif\b", s):
                    if stack:
                        stack.pop()
                elif re.match(r"#\s*pragma\s+warning\b", s):
                    top = stack[-1] if stack else ""
                    if top != "msvc":
                        self.fail("PRAGMA_GUARDED",
                                  "%s 出现无 _MSC_VER 守卫的 #pragma warning"
                                  "（GCC/Clang 下 -Wunknown-pragmas 刷屏）" % rel)
                    else:
                        self.ok()
            # 文件级配平完整性（stack 应回到空）
            if stack:
                self.warns.append("[WARN][PRAGMA_GUARDED] %s 的 #if/#endif 未配平（请人工检查）" % rel)

    # ---- G. 已删死文件不得复活 ----
    #     第 72 轮删除：InventoryPackets 死文件组（根 shim + 233 行旧类头 + 空壳 cpp）
    #     + Core/NeoLib_test.cpp（42 行孤儿 TU，只 include 上面那个头）。
    #     键的相对路径口径与 read()/其它判据一致（相对 application/，'/' 分隔）。
    DEAD_FILES = (
        "InventoryPackets.h",            # 根 shim
        "Packets/InventoryPackets.h",    # 233 行 / 7 个重名旧类
        "Packets/InventoryPackets.cpp",  # 空壳 TU
        "Core/NeoLib_test.cpp",          # 42 行孤儿 TU
    )

    def check_G(self):
        # G1 存在性：_OVERRIDE 命中即视为「复活」（自检注入用），磁盘存在即真复活。
        for rel in self.DEAD_FILES:
            if rel in _OVERRIDE:
                self.fail("DEAD_FILE_REVIVED",
                          "已删死文件 %s 复活（_OVERRIDE 注入）" % rel)
                return
            if os.path.exists(os.path.join(APP, rel.replace("/", os.sep))):
                self.fail("DEAD_FILE_REVIVED",
                          "已删死文件 %s 重新出现在磁盘上（第 72 轮删除后回潮）" % rel)
                return
        # G2 构建脚本回潮：CMakeLists 的**非注释代码行**不得引用这两个名字
        #    （⚠ 判据落在非注释行上：CMakeLists 上方本就有提到它们的说明注释）。
        for ln in read(CMAKELISTS).split("\n"):
            code = ln.split("#", 1)[0]   # CMake 的 # 是行内注释起点
            if "NeoLib_test" in code or "InventoryPackets" in code:
                self.fail("DEAD_FILE_REVIVED",
                          "application/CMakeLists.txt 代码行回潮引用已删死文件：%s"
                          % ln.strip())
                return
        self.ok()

    # ---- H. CHECK_BOUNDS 64 位提升 ----
    def check_H(self):
        src = strip_comments(read(PKT_MODULE))
        m = re.search(r"#define\s+CHECK_BOUNDS[^#]*", src, re.S)
        if not m:
            self.fail("PKT_BOUNDS64", "pkt_module.cpp 缺 CHECK_BOUNDS 宏")
            return
        macro = m.group(0)
        if re.search(r"\(Py_ssize_t\)\s*\(off\)\s*\+\s*\(Py_ssize_t\)\s*\(need\)", macro) and \
           re.search(r"\(need\)\s*<\s*0", macro):
            self.ok()
        else:
            self.fail("PKT_BOUNDS64",
                      "CHECK_BOUNDS 缺 (Py_ssize_t) 提升或 (need)<0 检查（int 域相加可回绕绕过）")
        if re.search(r"\(off\)\s*\+\s*\(need\)\s*>\s*\(len\)", macro):
            self.fail("PKT_BOUNDS64", "CHECK_BOUNDS 回潮出现 int 域相加形态 (off)+(need)>(len)")

    # ---- I. std::sto* 全库 try 防护 ----
    def check_I(self):
        pat = re.compile(r"std::sto(?:i|l|ul|ull|ll)\s*\(")
        found = 0
        for path in _ours_files():
            rel = os.path.relpath(path, APP).replace(os.sep, "/")
            if rel in _OVERRIDE:
                src = _OVERRIDE[rel]
            else:
                with io.open(path, "r", encoding="utf-8-sig", errors="replace") as f:
                    src = f.read()
            stripped = strip_comments(src)
            lines = stripped.split("\n")
            for idx, ln in enumerate(lines):
                if pat.search(ln):
                    found += 1
                    guarded = False
                    # 向上 8 行内找 try，且 try 与调用行之间不得有 '}'（块结束即防护失效）
                    lo = max(0, idx - 8)
                    for j in range(idx, lo - 1, -1):
                        seg = lines[j]
                        if "}" in seg and j != idx:
                            break
                        if re.search(r"\btry\b\s*\{", seg):
                            guarded = True
                            break
                    if not guarded:
                        self.fail("STO_GUARDED",
                                  "%s:%d 的 std::sto* 调用未见 try 防护（非法数字会 terminate 闪退）"
                                  % (rel, idx + 1))
                    else:
                        self.ok()
        if found == 0:
            self.fail("STO_GUARDED", "全库未发现任何 std::sto* 调用（检查器可能没看进东西）")

    def check_J(self, floor):
        if self.hits < floor:
            self.fail("FLOOR", "命中数 %d < 地板 %d（检查器很可能没看进东西）" % (self.hits, floor))

    # ---- K. m_hasAnyHandler 无监听者短路标志 ----
    def check_K(self):
        h = strip_comments(read(HANDLER_H))
        if re.search(r"std::atomic\s*<\s*bool\s*>\s+m_hasAnyHandler\s*\{\s*false\s*\}", h):
            self.ok()
        else:
            self.fail("HANDLER_FLAG",
                      "缺 std::atomic<bool> m_hasAnyHandler{false}（非原子跨线程读写是 UB）")
        # 写侧（register）store(true) 也必须在写锁内
        reg = _func_body(h, r"void\s+registerEventHandler\s*\(")
        if reg and re.search(r"store\s*\(\s*true", reg) and re.search(r"unique_lock|lock_guard", reg):
            self.ok()
        else:
            self.fail("HANDLER_FLAG", "registerEventHandler 未在写锁内 store(true)（置位无锁）")
        # 清空侧 store(false) 必须在持写锁的函数体内。
        # ⚠ 不用函数名猜测（clear* 覆盖不到 clearAllEvent 的全部兄弟）：
        #   直接对每个 store(false) 命中点，向前回溯最近的大括号边界取所在函数体，
        #   判该体内是否出现 lock_guard / unique_lock。
        h_raw = strip_comments(read(HANDLER_H))
        stale_ok = True
        for m in re.finditer(r"m_hasAnyHandler\.store\s*\(\s*false", h_raw):
            # 向前找最近的开括号（函数体起点）
            open_brace = h_raw.rfind("{", 0, m.start())
            if open_brace < 0:
                stale_ok = False
                break
            body = _brace_body(h_raw, open_brace)
            if not re.search(r"lock_guard|unique_lock|shared_lock", body):
                stale_ok = False
                break
        if stale_ok:
            self.ok()
        else:
            self.fail("HANDLER_FLAG",
                      "store(false) 出现在未持锁的函数体内（清空侧标志无锁写入）")
        # 内存序：本标志的 store/load 一律 relaxed（不用于同步其它数据）
        bad = re.findall(r"m_hasAnyHandler\.(?:store|load)\s*\([^,)]*,\s*(std::memory_order_\w+)", h)
        if bad and any(mo != "std::memory_order_relaxed" for mo in bad):
            self.fail("HANDLER_FLAG", "m_hasAnyHandler 用了非 relaxed 内存序（%s）" % set(bad))
        else:
            self.ok()

    # ---- L. snapshotInputAndRemove 合并入口 ----
    def check_L(self):
        h = strip_comments(read(LOCALPLAYER_H))
        body = _func_body(h, r"snapshotInputAndRemove\s*\(\s*PlayerAuthInputData\s+\w+\s*\)")
        if body is None:
            self.fail("INPUT_SNAPSHOT", "LocalPlayer.h 缺 snapshotInputAndRemove 合并入口")
            return
        if re.search(r"lock_guard|unique_lock|shared_lock", body):
            self.ok()
        else:
            self.fail("INPUT_SNAPSHOT", "snapshotInputAndRemove 未加锁（inputData 无保护）")
        # 顺序：先拷贝快照，再 erase（反了会漏掉被删的值）
        m_copy = re.search(r"=\s*inputData\s*;", body)
        m_erase = re.search(r"inputData\.erase\s*\(", body)
        if m_copy and m_erase and m_copy.start() < m_erase.start():
            self.ok()
        else:
            self.fail("INPUT_SNAPSHOT",
                      "snapshotInputAndRemove 的顺序不是「先拷贝快照、再 erase」"
                      "（顺序反了返回的快照会漏掉被删的值）")
        if "return snap" in body or "return " in body:
            self.ok()
        else:
            self.fail("INPUT_SNAPSHOT", "snapshotInputAndRemove 未返回快照")

    # ---- M. NeoEnsureEntity 四件套 ----
    def check_M(self):
        h = strip_comments(read(NEOLIB_H))
        cpp = strip_comments(read(NEOLIB_CPP))
        py = strip_comments(read(PY_NEOLIB))
        if re.search(r"\bvoid\s+NeoEnsureEntity\s*\(", h):
            self.ok()
        else:
            self.fail("ENSURE_ENTITY", "NeoLib.h 缺 NeoEnsureEntity 声明")
        if re.search(r"\bvoid\s+NeoEnsureEntity\s*\([^)]*\)\s*\{", cpp):
            self.ok()
        else:
            self.fail("ENSURE_ENTITY", "NeoLib.cpp 缺 NeoEnsureEntity 定义（会 LNK2001）")
        if re.search(r"\bNeoEnsureEntity\s*\(", py):
            self.ok()
        else:
            self.fail("ENSURE_ENTITY",
                      "py_neolib.cpp 无 NeoEnsureEntity 调用点（有实现零调用 ⇒ 实体位置被抹 0）")

    # ---- N. CrashGuard 全局崩溃捕获（第 90 轮） ----
    def check_N(self):
        cpp = strip_comments(read(CG_CPP))
        h   = strip_comments(read(CG_H))
        app = strip_comments(read(APP_CPP))

        if re.search(r"SetUnhandledExceptionFilter\s*\(\s*OnUnhandledException\s*\)", cpp):
            self.ok()
        else:
            self.fail("CRASHGUARD",
                      "CrashGuard.cpp 未安装 SetUnhandledExceptionFilter"
                      "（Windows 原生崩溃永远抓不到）")
        # ⚠ 必须带词边界：`MiniDumpWriteDumpFn`（类型别名）也含该子串，
        #   不加界会被「只留类型别名、抹掉取函数地址那行」的空实现骗过（自检抓出）。
        if re.search(r"\bMiniDumpWriteDump\b", cpp):
            self.ok()
        else:
            self.fail("CRASHGUARD",
                      "CrashGuard.cpp 缺 MiniDumpWriteDump（没有 dump 可事后回放）")
        if re.search(r"sigaction\s*\(\s*sig\s*,", cpp) and re.search(r"SIGSEGV", cpp):
            self.ok()
        else:
            self.fail("CRASHGUARD",
                      "CrashGuard.cpp 缺 POSIX sigaction(SIGSEGV...) 安装（Linux/Termux 段错误抓不到）")
        n_term = len(re.findall(r"std::set_terminate\s*\(\s*OnTerminate\s*\)", cpp))
        if n_term >= 2:
            self.ok()
        else:
            self.fail("CRASHGUARD",
                      "std::set_terminate(OnTerminate) 仅 %d 处（应 2：Windows / POSIX 各一）"
                      "—— 未捕获 C++ 异常会静默 terminate" % n_term)

        # 信号处理器内不得出现非异步信号安全的构造（会 malloc / 取锁 / 不可重入）
        body = _func_body(cpp, r"void\s+OnFatalSignal\s*\(\s*int\s+sig\s*\)")
        if body is None:
            self.fail("CRASHGUARD", "找不到 OnFatalSignal(POSIX) 定义")
        else:
            bad = set(re.findall(
                r"\bstd::string\b|\bstd::to_string\b|\bsnprintf\b|\bprintf\b|"
                r"\bmalloc\s*\(|\bfree\s*\(|\bnew\s+[A-Za-z_]", body))
            if bad:
                self.fail("CRASHGUARD",
                          "OnFatalSignal 内出现非异步信号安全的调用：%s"
                          "（信号上下文里 malloc/取锁 = 自锁或未定义行为）" % sorted(bad))
            else:
                self.ok()
        if re.search(r"backtrace_symbols_fd", cpp):
            self.ok()
        else:
            self.warns.append("[WARN][CRASHGUARD] POSIX 侧未使用 backtrace_symbols_fd（栈信息会退化）")

        # 接线唯一证据
        if re.search(r"CrashGuard::Install\s*\(", app):
            self.ok()
        else:
            self.fail("CRASHGUARD",
                      "application.cpp 无 CrashGuard::Install 调用点（有实现未接线）")

        # 分层纯净：必须零工程依赖，才能独立编译进对照实验
        for rel, src in ((CG_H, h), (CG_CPP, cpp)):
            if re.search(r'#include\s*"(Logger\.h|Python\.h|StartupParams\.h|'
                         r'ConfigLoader\.h|ClientInstance\.h)"', src):
                self.fail("CRASHGUARD",
                          "%s 依赖了工程内模块（应保持零依赖，便于独立对照编译）" % rel)
            else:
                self.ok()

        self._check_equiv_kit("CRASHGUARD", "crash_guard")

    # ---- O. --impl 实现通道（第 90 轮） ----
    def check_O(self):
        sp_h   = strip_comments(read(SP_H))
        sp_cpp = strip_comments(read(SP_CPP))
        app    = strip_comments(read(APP_CPP))
        impl_h = strip_comments(read(IMPL_H))

        if re.search(r"enum\s+class\s+ImplMode\s*\{[^}]*\bCpp\b[^}]*\bPython\b", sp_h) and \
           re.search(r"static\s+bool\s+UseCpp\s*\(\s*\)", sp_h):
            self.ok(2)
        else:
            self.fail("IMPL_SWITCH", "StartupParams.h 缺 enum class ImplMode 或 UseCpp() 便捷判据")
        if re.search(r"Params::impl\s*=\s*Params::ImplMode::Cpp", sp_cpp):
            self.ok()
        else:
            self.fail("IMPL_SWITCH",
                      "StartupParams.cpp 未把 Params::impl 默认设为 Cpp（默认必须与改造前一致）")

        # extra_callbacks 的「唯一派生赋值点」——这是本开关最容易漂移的地方
        # ⚠ 派生式的正则必须把 true/false 排除掉 —— 它们同样满足 [A-Za-z_]\w*，
        #   否则默认值那行会被误当成第二个派生赋值点（实测踩过）。
        derived = r"Params::extra_callbacks\s*=\s*(?!true\b|false\b|nullptr\b)[A-Za-z_]\w*\s*;"
        n_literal = len(re.findall(r"Params::extra_callbacks\s*=\s*(?:true|false)\s*;", app))
        n_derived = len(re.findall(derived, app))
        if n_literal == 1 and re.search(r"Params::extra_callbacks\s*=\s*true\s*;", app):
            self.ok()
        else:
            self.fail("IMPL_SWITCH",
                      "application.cpp 里 extra_callbacks 的字面量赋值有 %d 处（应恰好 1 处且为 true："
                      "默认值；散落赋值会让「谁生效」取决于参数顺序）" % n_literal)
        if n_derived == 1:
            self.ok()
        else:
            self.fail("IMPL_SWITCH",
                      "application.cpp 里 extra_callbacks 的派生赋值有 %d 处（应恰好 1 处：解析收口）"
                      % n_derived)
        m_res = re.search(r"ImplSwitchLogic::Resolve\s*\(", app)
        m_asg = re.search(derived, app)
        if m_res and m_asg and m_res.start() < m_asg.start():
            self.ok()
        else:
            self.fail("IMPL_SWITCH",
                      "extra_callbacks 的派生赋值未落在 ImplSwitchLogic::Resolve() 之后"
                      "（规则被绕过）")

        for rel, name in IMPL_GATED:
            if re.search(r"Params::UseCpp\s*\(\s*\)", strip_comments(read(rel))):
                self.ok()
            else:
                self.fail("IMPL_SWITCH",
                          "%s 不判 Params::UseCpp()（--impl=python 时不会交回 Python）" % name)

        # O7 启动器门禁：init 的加载点必须唯一且受 PythonLauncherNeeded 守卫。
        pyrt     = strip_comments(read(PY_RUNTIME_CPP))
        n_import = len(re.findall(r'PyRun_SimpleString\s*\(\s*"import init"\s*\)', pyrt))
        n_call   = len(re.findall(r"LoadPythonLauncher\s*\(\s*\)\s*;", pyrt))
        launcher = _func_body(pyrt, r"static\s+void\s+LoadPythonLauncher\s*\(\s*\)")
        if (n_import == 1 and n_call >= 2 and launcher is not None and
                re.search(r"PythonLauncherNeeded\s*\(", launcher) and
                re.search(r"return\s*;", launcher)):
            self.ok(4)
        else:
            self.fail("IMPL_SWITCH",
                      "PythonRuntime.cpp 的 init 加载点不合规："
                      "`PyRun_SimpleString(\"import init\")` 有 %d 处（应恰好 1：收敛进受守卫的 "
                      "LoadPythonLauncher）、`LoadPythonLauncher();` 调用 %d 处（应 >= 2：MCP + "
                      "source 两条分支）、守卫体判定=%s（须判 ImplSwitchLogic::PythonLauncherNeeded "
                      "且有跳过分支）—— 散落的裸 import init 会让「默认 impl=cpp 不依赖 "
                      "source/init.py」这条契约漂移"
                      % (n_import, n_call,
                         "命中" if (launcher is not None and
                                    re.search(r"PythonLauncherNeeded\s*\(", launcher) and
                                    re.search(r"return\s*;", launcher)) else "未命中"))

        # 纯逻辑层必须零依赖
        if re.search(r'#include\s*"', impl_h):
            self.fail("IMPL_SWITCH",
                      "Core/ImplSwitch.h 引了工程内头文件（该层必须零依赖，才能独立对照编译）")
        else:
            self.ok()

        self._check_equiv_kit("IMPL_SWITCH", "impl_switch")

    # ---- P. main 顶层兜底（第 90 轮） ----
    def check_P(self):
        app = strip_comments(read(APP_CPP))

        # 判据只要求「main 里确实**调用**了 VectorMain」，不锚定 return 形式：
        # 实际代码是 const int rc = VectorMain(argc, argv); ...; return rc;
        # （比直接 return 多接了 Params::exitRequested 的退出码透传，语义更强）。
        # 旧判据写死 return\s+VectorMain(...)，对这种更强的写法反而报 FAIL —— 假阳性。
        if re.search(r"static\s+int\s+VectorMain\s*\(", app) and \
           re.search(r"\bVectorMain\s*\(\s*argc\s*,\s*argv\s*\)", app):
            self.ok(2)
        else:
            self.fail("TOPLEVEL_GUARD",
                      "缺 static int VectorMain(...) 或 int main 未调用它（顶层兜底无从挂载）")

        body = _func_body(app, r"int\s+main\s*\(\s*int\s+argc\s*,\s*char\s*\*\s*argv\s*\[\s*\]\s*\)")
        if body is None:
            self.fail("TOPLEVEL_GUARD", "找不到 main 定义")
        else:
            if re.search(r"\btry\s*\{", body) and \
               re.search(r"catch\s*\(\s*const\s+std::exception\s*&", body) and \
               re.search(r"catch\s*\(\s*\.\.\.\s*\)", body):
                self.ok(3)
            else:
                self.fail("TOPLEVEL_GUARD",
                          "main 未用 try / catch(std::exception&) / catch(...) 三层包住 VectorMain"
                          "（逃逸异常会直接 terminate，来不及写日志）")
            n_report = len(re.findall(r"CrashGuard::ReportFatal", body))
            if n_report >= 2:
                self.ok()
            else:
                self.fail("TOPLEVEL_GUARD",
                          "main 的 catch 未全部走 CrashGuard::ReportFatal（仅 %d 处）" % n_report)

        ab = _func_body(app, r"CrashOptions\s+ApplyCrashOptions\s*\(")
        if ab and "--no-crash-guard" in ab and "--crash-log" in ab and "--crash-log=" in ab:
            self.ok()
        else:
            self.fail("TOPLEVEL_GUARD",
                      "ApplyCrashOptions 未同时处理 --no-crash-guard 与 --crash-log[=路径]")

        # P4：VectorMain 末尾必须显式 return。
        # 它从 `main` 拆出来后，末端 else 分支（无参数独立模式）落到函数尾不再是
        # 「隐式 return 0」而是 UB；MSVC 报 C4715 且**只在真实编译时产生**（/Zs 测不出）。
        # ⚠ 必须锚定**定义**（`)\s*{`），不能用 _func_body 的「找下一个 {」——
        #   本文件前面有 `static int VectorMain(...);` 的**前置声明**，那是唯一匹配时
        #   _func_body 会顺着找到紧随其后的 `main` 的 `{`，于是判据看的是 main 的体
        #   （自检里表现为「变异未被捕获」）。
        md = re.search(r"static\s+int\s+VectorMain\s*\(\s*int\s+argc\s*,\s*char\s*\*\s*"
                       r"argv\s*\[\s*\]\s*\)\s*\{", app)
        if md is None:
            self.fail("TOPLEVEL_GUARD", "找不到 static int VectorMain(...) 的**定义**")
        else:
            tail = _brace_body(app, md.end() - 1).rstrip()
            if re.search(r"\breturn\b[^;]*;\s*$", tail) or \
               re.search(r"\bWaitForever\s*\(\s*\)\s*;\s*$", tail):
                self.ok()
            else:
                self.fail("TOPLEVEL_GUARD",
                          "VectorMain 末尾不是 return / [[noreturn]] 调用"
                          "（落到非 main 函数尾是 UB；MSVC 报 C4715，且 /Zs 语法检查测不出）")

    # ---- Q. --logger 的日志等级（第 93 轮） ----
    def check_Q(self):
        ll     = strip_comments(read(LL_H))
        logh   = strip_comments(read(LOGGER_H))
        logc   = strip_comments(read(LOGGER_CPP))
        sp_h   = strip_comments(read(SP_H))
        sp_cpp = strip_comments(read(SP_CPP))
        app    = strip_comments(read(APP_CPP))

        # Q1 纯逻辑层齐备
        if re.search(r"enum\s+class\s+Level\s*\{[^}]*\bAll\b[^}]*\bErrorOnly\b", ll):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "Core/LogLevelLogic.h 缺 enum class Level { All, ErrorOnly }")
        for pat, what in ((r"inline\s+bool\s+ParseLevel\s*\(", "ParseLevel"),
                          (r"inline\s+bool\s+ShouldEmit\s*\(", "ShouldEmit"),
                          (r"inline\s+const\s+char\s*\*\s*Describe\s*\(", "Describe")):
            if re.search(pat, ll):
                self.ok()
            else:
                self.fail("LOG_LEVEL", "Core/LogLevelLogic.h 缺 %s" % what)

        # Q2 纯逻辑层零依赖
        if re.search(r'#include\s*"', ll):
            self.fail("LOG_LEVEL",
                      "Core/LogLevelLogic.h 引了工程内头文件（该层必须零依赖，才能独立对照编译）")
        else:
            self.ok()

        # Q3 kErrorBit 必须 == Logger.h 的 LOG_ERROR 位（跨文件字面量机械比对）
        kb  = re.search(r"kErrorBit\s*=\s*\(\s*1u\s*<<\s*(\d+)\s*\)", ll)
        err = re.search(r"#define\s+LOG_ERROR\s+\(\s*1\s*<<\s*(\d+)\s*\)", logh)
        if kb and err and kb.group(1) == err.group(1):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "kErrorBit(%s) 与 Logger.h 的 LOG_ERROR 位(%s) 不一致或取不到 —— "
                      "「只错误」会放行错误的类别位"
                      % (kb.group(1) if kb else "?", err.group(1) if err else "?"))

        # Q4 唯一权威：成员 + 默认 All
        if re.search(r"static\s+LogLevelLogic::Level\s+logLevel\s*;", sp_h):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "StartupParams.h 缺 static LogLevelLogic::Level logLevel 成员")
        if re.search(r"Params::logLevel\s*=\s*LogLevelLogic::Level::All\s*;", sp_cpp):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "StartupParams.cpp 未把 Params::logLevel 默认设为 All"
                      "（默认必须 = 加等级之前的既有行为）")

        # Q5 等级闸门必须落在全部五个入口（漏一个就有一类输出绕过 --logger=error）
        gates = (
            (logh, r"bool\s+isEnabled\s*\(",              "isEnabled（LOG 宏走这里）"),
            (logh, r"void\s+log\s*\(\s*uint32_t\s+category", "log 模板"),
            (logh, r"void\s+log_\s*\(\s*(?:const\s+)?char\s*\*", "log_(char*)"),
            (logh, r"void\s+log_\s*\(\s*const\s+std::string\s*&", "log_(std::string&)"),
            (logc, r"void\s+Logger::logv\s*\(",            "logv"),
        )
        for src, sig, tag in gates:
            b = _func_body(src, sig)
            if b and re.search(r"levelAllows\s*\(", b):
                self.ok()
            else:
                self.fail("LOG_LEVEL",
                          "Logger::%s 未过等级闸门（该类输出会绕过 --logger=error）" % tag)

        # Q5b ShouldEmit 两侧判据都在，否则等级形同虚设
        sb = _func_body(ll, r"inline\s+bool\s+ShouldEmit\s*\(")
        if sb and re.search(r"kErrorBit", sb) and re.search(r"Level::All", sb):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "ShouldEmit 未按等级裁剪（体内必须同时出现 `Level::All` 与 `kErrorBit`）")

        # Q6 application.cpp 的解析与收口
        if re.search(r'"--logger="', app):
            self.ok()
        else:
            self.fail("LOG_LEVEL", "application.cpp 未解析 --logger= 取值（等级无从指定）")
        n_call = len(re.findall(r"ApplyLoggerOption\s*\(", app))
        if n_call >= 3:   # 1 定义 + 2 调用（裸 --logger / --logger=xxx）
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "ApplyLoggerOption 出现 %d 处（应 >= 3：定义 1 + 裸 --logger 与 "
                      "--logger=xxx 各 1）—— 两条路径必须走同一函数才不会打架" % n_call)
        n_sync = len(re.findall(
            r"Logger::getInstance\(\)\.setLevel\s*\(\s*Params::logLevel\s*\)", app))
        if n_sync == 1:
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "application.cpp 里 setLevel(Params::logLevel) 有 %d 处（应恰好 1：解析收口）"
                      % n_sync)
        n_write = len(re.findall(r"Params::logLevel\s*=", app))
        if n_write == 1:
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "application.cpp 里 Params::logLevel 有 %d 个赋值点（应恰好 1：等级唯一权威）"
                      % n_write)

        # Q7 对照三件套
        self._check_equiv_kit("LOG_LEVEL", "log_level")

        # Q8 根 shim
        if os.path.exists(os.path.join(APP, LL_SHIM)):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "缺根 shim application/%s（MSVC INCLUDE 无子目录，会 C1083）" % LL_SHIM)

        # ---- Q9 VERBOSE 独立维度（第 98 轮）----
        # 逐包/高频日志（onSetActorData / MovePlayer / MoveActorDelta …）都在 LOG_VERBOSE 类别。
        # 该类别**必须默认关闭**，且不能被任意一处 initialize() 冲开 —— 否则常驻刷屏。
        # 四处机械判据（缺任一处都可能让 VERBOSE 复活）：
        #   Q9a 默认掩码宏排除 VERBOSE；Q9b initialize 默认参数用它；
        #   Q9c initialize 实现剥离 VERBOSE 且按 verboseEnabled_ 回填；
        #   Q9d Logger 有 setVerbose/verboseEnabled_；Q9e Params::logVerbose 默认 false；
        #   Q9f application.cpp 解析 --verbose + 收口恰好 1 处 + 赋值恰好 1 处。
        if re.search(r"LOG_DEFAULT_ENABLED_CATEGORIES\s+\(\s*0xFFFFFFFFu?\s*&\s*~", logh):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "Logger.h 的 LOG_DEFAULT_ENABLED_CATEGORIES 未排除 LOG_VERBOSE"
                      "（VERBOSE 会被默认打开 ⇒ 逐包日志常驻刷屏）")
        m_init = re.search(
            r"void\s+initialize\s*\(\s*uint32_t\s+enabledCategories\s*=\s*([^)]+)\)", logh)
        if m_init and "LOG_DEFAULT_ENABLED_CATEGORIES" in m_init.group(1):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "Logger::initialize 默认参数不是 LOG_DEFAULT_ENABLED_CATEGORIES"
                      "（曾误用裸 0xFFFFFFFF ⇒ 把「默认关闭」的 VERBOSE 又打开）")
        ib = _func_body(logc, r"void\s+Logger::initialize\s*\(")
        if ib and re.search(r"~\s*\(?\s*\(?\s*uint32_t\s*\)?\s*\)?\s*LOG_VERBOSE", ib) \
              and re.search(r"verboseEnabled_", ib):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "Logger::initialize 未剥离 LOG_VERBOSE / 未按 verboseEnabled_ 回填"
                      "（VERBOSE 会随任一处 initialize() 复活）")
        if re.search(r"void\s+setVerbose\s*\(\s*bool\s+\w+\s*\)", logh) \
              and re.search(r"verboseEnabled_", logh):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "Logger 缺 setVerbose / verboseEnabled_（VERBOSE 无独立开关）")
        if re.search(r"static\s+bool\s+logVerbose\s*;", sp_h):
            self.ok()
        else:
            self.fail("LOG_LEVEL", "StartupParams.h 缺 static bool logVerbose")
        if re.search(r"Params::logVerbose\s*=\s*false\s*;", sp_cpp):
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "StartupParams.cpp 未把 Params::logVerbose 默认设为 false")
        if re.search(r'"--verbose"', app):
            self.ok()
        else:
            self.fail("LOG_LEVEL", "application.cpp 未解析 --verbose（VERBOSE 无开启途径）")
        n_vsync = len(re.findall(
            r"setVerbose\s*\(\s*Params::logVerbose\s*\)", app))
        if n_vsync == 1:
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "application.cpp 里 setVerbose(Params::logVerbose) 有 %d 处"
                      "（应恰好 1：解析收口）" % n_vsync)
        n_vwrite = len(re.findall(r"Params::logVerbose\s*=", app))
        if n_vwrite == 1:
            self.ok()
        else:
            self.fail("LOG_LEVEL",
                      "application.cpp 里 Params::logVerbose 有 %d 个赋值点"
                      "（应恰好 1：VERBOSE 唯一权威）" % n_vwrite)

    # ---- 对照实验三件套（N8 / O6 共用） ----
    def _check_equiv_kit(self, tag, key):
        sh, drv = TOOL_FILES[key]
        if exists_tool(sh) and exists_tool(drv):
            self.ok(2)
        else:
            self.fail(tag, "对照实验三件套缺失：tools/%s 或 tools/%s" % (sh, drv))
        # 被测真身必须**同源**（脚本里读到它），否则「对照」名不副实
        if TOOL_MUT_SRC[key] in read_tool(sh):
            self.ok()
        else:
            self.fail(tag, "%s 未指向真身源 %s（对照实验不能改副本）" % (sh, TOOL_MUT_SRC[key]))
        order = mut_before_include_ok(sh)
        if order is True:
            self.ok()
        elif order is False:
            self.fail(tag, "%s 里 -I \"$MUT_DIR\" 未排在 -I \"$ROOT/application\" 之前"
                           "（阳性对照恒过、假绿）" % sh)
        else:
            self.fail(tag, "%s 无法判定 $MUT_DIR 与 $ROOT/application 的 -I 顺序" % sh)

    def run(self, floor=16):
        self.check_A()
        self.check_B()
        self.check_C()
        self.check_D()
        self.check_E()
        self.check_F()
        self.check_G()
        self.check_H()
        self.check_I()
        self.check_K()
        self.check_L()
        self.check_M()
        self.check_N()
        self.check_O()
        self.check_P()
        self.check_Q()
        self.check_J(floor)
        return self


# ---------------------- 自检（阳性对照） ----------------------
SELFTEST_CASES = [
    # (名称, 源文件, 变更函数, 期望是否 FAIL)
    # ⚠ 变更函数为 None 时表示「模拟该路径的已删文件复活」（check_G 专用）。
    ("撤掉 kMaxMsgpackDepth", AI_RESP_H,
     lambda s: s.replace("static constexpr uint32_t kMaxMsgpackDepth = 64;",
                         "static constexpr uint32_t kNope = 64;"), True),
    ("skip 撤掉深度参数", AI_RESP_H,
     lambda s: s.replace("bool skip(uint32_t depth = 0) {",
                         "bool skip() {"), True),
    ("撤掉深度检查行", AI_RESP_H,
     lambda s: s.replace("if (depth > kMaxMsgpackDepth) return false;", ""), True),
    ("u32le 撤掉边界检查", SUBCHUNK_H,
     lambda s: s.replace("if (off + 4 > n) { off = n; return 0; }", ""), True),
    ("avail(9) 改回 avail(6)", SUBCHUNK_CPP,
     lambda s: s.replace("if (!r.avail(9)) return false;",
                         "if (!r.avail(6)) return false;"), True),
    ("takeQuitGameHandle 改回裸读", CLIENT_CPP,
     lambda s: s.replace("= takeQuitGameHandle();", "= m_quitGameHandel;"), True),
    ("调用约定宏回退 __attribute__", IDA_MACROS,
     lambda s: s.replace("#define __cdecl\n", "#define __cdecl    __attribute__((cdecl))\n"), True),
    ("CallbackManager 加回 utf8ToGbk", CALLBACK_CPP,
     lambda s: s.replace('line += " - " + d.message;',
                         'line += " - " + WindowsEncodingConverter::utf8ToGbk(d.message);'), True),
    ("LoginAuth.h 撤掉 pragma 守卫", LOGINAUTH_H,
     lambda s: s.replace("#if defined(_MSC_VER)\n#pragma warning(disable: 4996)\n#endif",
                         "#pragma warning(disable: 4996)"), True),
    ("CMakeLists 回潮引用 NeoLib_test", CMAKELISTS,
     lambda s: s + '\nlist(APPEND APP_SOURCES "NeoLib_test.cpp")\n', True),
    ("死文件复活 NeoLib_test.cpp", "Core/NeoLib_test.cpp", None, True),
    ("死文件复活 InventoryPackets.h", "Packets/InventoryPackets.h", None, True),
    ("CHECK_BOUNDS 回退 int 相加", PKT_MODULE,
     lambda s: s.replace(
         "if ((off) < 0 || (need) < 0 || \\\n"
         "        (Py_ssize_t)(off) + (Py_ssize_t)(need) > (Py_ssize_t)(len)) { \\",
         "if ((off) < 0 || (off) + (need) > (len)) { \\"), True),
    ("撤掉 --ServerPort 的 try 防护", APP_CPP,
     lambda s: s.replace("try {", "{     "), True),
    ("m_hasAnyHandler 改非原子", HANDLER_H,
     lambda s: s.replace("std::atomic<bool> m_hasAnyHandler{false};",
                         "bool m_hasAnyHandler = false;"), True),
    ("m_hasAnyHandler 内存序改 seq_cst", HANDLER_H,
     lambda s: s.replace("m_hasAnyHandler.store(true, std::memory_order_relaxed);",
                         "m_hasAnyHandler.store(true, std::memory_order_seq_cst);"), True),
    ("snapshotInputAndRemove 去掉锁", LOCALPLAYER_H,
     lambda s: s.replace(
         "std::lock_guard<std::mutex> lk(m_mutex);\n        std::vector<PlayerAuthInputData> snap = inputData;",
         "std::vector<PlayerAuthInputData> snap = inputData;"), True),
    ("NeoEnsureEntity 撤掉 py 调用点", PY_NEOLIB,
     lambda s: s.replace("NeoEnsureEntity(entity_unique_id, entity_runtime_id, entity_type ? entity_type : \"\");",
                         "/*removed*/"), True),

    # ---- 第 90 轮：CrashGuard（N） ----
    ("CrashGuard 撤掉 SEH 顶层过滤器", CG_CPP,
     lambda s: s.replace("::SetUnhandledExceptionFilter(OnUnhandledException);",
                         "/*removed*/"), True),
    ("CrashGuard 撤掉 minidump", CG_CPP,
     lambda s: s.replace("MiniDumpWriteDump", "MiniDumpWriteDumpX"), True),
    ("CrashGuard 撤掉两处 set_terminate", CG_CPP,
     lambda s: s.replace("std::set_terminate(OnTerminate);", "/*removed*/"), True),
    ("CrashGuard 信号处理器里塞 std::string", CG_CPP,
     lambda s: s.replace("    char buf[768];",
                         "    std::string unsafe_; char buf[768];"), True),
    ("CrashGuard 拆掉 Install 调用点", APP_CPP,
     lambda s: s.replace("CrashGuard::Install(crashOpt.logPath);", "/*removed*/"), True),

    # ---- 第 90 轮：--impl 实现通道（O） ----
    ("impl 默认改成 Python", SP_CPP,
     lambda s: s.replace("Params::impl = Params::ImplMode::Cpp;",
                         "Params::impl = Params::ImplMode::Python;"), True),
    ("HostMain 不判 UseCpp", HOSTMAIN_CPP,
     lambda s: s.replace("Params::UseCpp()", "true"), True),
    ("GameStartup 不判 UseCpp", GAMESTART_CPP,
     lambda s: s.replace("Params::UseCpp()", "true"), True),
    ("McpRpcHandler 不判 UseCpp", MCPRPC_CPP,
     lambda s: s.replace("Params::UseCpp()", "true"), True),
    ("extra_callbacks 出现第二个赋值点", APP_CPP,
     lambda s: s.replace("Params::extra_callbacks = finalExtraCallbacks;",
                         "Params::extra_callbacks = false;"), True),

    # ---- 第 95 轮：init 加载点门禁（O7） ----
    ("import init 脱离守卫（散落裸调用）", PY_RUNTIME_CPP,
     lambda s: s.replace("LoadPythonLauncher();",
                         'PyRun_SimpleString("import init");', 1), True),
    ("LoadPythonLauncher 撤掉守卫", PY_RUNTIME_CPP,
     lambda s: s.replace(
         "if (!ImplSwitchLogic::PythonLauncherNeeded(Params::UseCpp(), Params::extra_callbacks)) {",
         "if (false) {"), True),

    # ---- 第 90 轮：main 顶层兜底（P） ----
    ("main 撤掉 catch(...)", APP_CPP,
     lambda s: s.replace(
         '    catch (...) {\n'
         '        CrashGuard::ReportFatal("main", "uncaught non-std C++ exception");\n'
         '    }\n', ""), True),
    ("ApplyCrashOptions 撤掉 --no-crash-guard", APP_CPP,
     lambda s: s.replace('a == "--no-crash-guard"', 'a == "--nope"'), True),
    # 第 91 轮：VectorMain 末尾 return 被删 ⇒ 落到函数尾（UB / MSVC C4715）
    ("VectorMain 撤掉末尾 return", APP_CPP,
     lambda s: s.replace("    return 0;\n}", "}"), True),

    # ---- 第 93 轮：--logger 的日志等级（Q） ----
    ("LogLevelLogic ShouldEmit 恒放行", LL_H,
     lambda s: s.replace("return lv == Level::All || (category & kErrorBit) != 0;",
                         "return true;"), True),
    ("kErrorBit 位改成 (1u << 3)", LL_H,
     lambda s: s.replace("constexpr uint32_t kErrorBit = (1u << 2);",
                         "constexpr uint32_t kErrorBit = (1u << 3);"), True),
    ("logLevel 默认改 ErrorOnly", SP_CPP,
     lambda s: s.replace("Params::logLevel = LogLevelLogic::Level::All;",
                         "Params::logLevel = LogLevelLogic::Level::ErrorOnly;"), True),
    ("Logger isEnabled 不查等级", LOGGER_H,
     lambda s: s.replace("&& levelAllows(category)", ""), True),
    ("撤掉 setLevel 收口同步", APP_CPP,
     lambda s: s.replace("Logger::getInstance().setLevel(Params::logLevel);",
                         "/*removed*/"), True),
    ("撤掉 --logger= 分支", APP_CPP,
     lambda s: s.replace('parm[i].rfind("--logger=", 0)',
                         'parm[i].rfind("--nope=", 0)'), True),

    # ---- 第 98 轮：VERBOSE 独立维度（Q9） ----
    ("LOG_DEFAULT 掩码不再排除 VERBOSE", LOGGER_H,
     lambda s: s.replace("(0xFFFFFFFFu & ~((uint32_t)LOG_VERBOSE))", "(0xFFFFFFFFu)"), True),
    ("initialize 默认参数改回裸 0xFFFFFFFF", LOGGER_H,
     lambda s: s.replace("uint32_t enabledCategories = LOG_DEFAULT_ENABLED_CATEGORIES",
                         "uint32_t enabledCategories = 0xFFFFFFFF"), True),
    ("initialize 不再剥离 VERBOSE", LOGGER_CPP,
     lambda s: s.replace("uint32_t mask = enabledCategories & ~((uint32_t)LOG_VERBOSE);",
                         "uint32_t mask = enabledCategories;"), True),
    ("撤掉 setVerbose 收口同步", APP_CPP,
     lambda s: s.replace("Logger::getInstance().setVerbose(Params::logVerbose);",
                         "/*removed*/"), True),

    ("原样不动", None, None, False),
]


def selftest():
    global _OVERRIDE
    ok = 0
    total = 0
    for name, rel, fn, want_fail in SELFTEST_CASES:
        total += 1
        _OVERRIDE = {}
        if rel is not None:
            if fn is not None:
                _OVERRIDE[rel] = fn(read(rel))
            else:
                # fn=None：模拟「已删文件复活」。check_G 的存在性判据只看键是否
                # 落在 _OVERRIDE 上，不读内容，故写入任意占位串即可。
                _OVERRIDE[rel] = "/* resurrected dead file (selftest) */\n"
        c = Checker().run(floor=0)
        got_fail = (len(c.fails) > 0)
        _OVERRIDE = {}
        status = "OK " if got_fail == want_fail else "!! "
        if got_fail == want_fail:
            ok += 1
        print("  %s %-32s want_fail=%-5s got=%-5s (%d fails)"
              % (status, name, want_fail, got_fail, len(c.fails)))
    print("自检：%d/%d 通过" % (ok, total))
    return 0 if ok == total else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()

    c = Checker().run(floor=30)
    print("=== 崩溃面 / 跨平台加固审计（真实源码）===")
    print("扫描：skip 深度 / SubChunk 边界 / quitGame 锁 / 调用约定宏 / utf8ToGbk /"
          " pragma 守卫 / 死文件复活 / CHECK_BOUNDS / std::sto* 防护 /"
          " CrashGuard 三层捕获 / --impl 实现通道（含 init 加载点门禁） /"
          " main 顶层兜底（含 VectorMain 末尾返回） / --logger 日志等级")
    print("命中数 = %d" % c.hits)
    for m in c.fails:
        print(m)
    for m in c.warns:
        print(m)
    print("FAIL = %d 处 | WARN = %d 处" % (len(c.fails), len(c.warns)))
    return 1 if c.fails else 0


if __name__ == "__main__":
    sys.exit(main())
