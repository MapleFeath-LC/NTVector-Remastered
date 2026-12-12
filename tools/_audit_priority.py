# -*- coding: utf-8 -*-
"""事件优先级维度审计（M16，方案 A）：注册表必须有 priority 维度，且快照必须**降序**拼接。

为什么需要这个检查器
------------------
外部契约 = ToolDelta `tooldelta/internal/packet_handler.py:14-88`：

    dict_packet_listener_with_priority: dict[int, dict[int, list[cb]]] = {}
    def add_dict_packet_listener(packet_id, cb, priority: int = 0): ...
    def _handle_dict_packet(self, packetID, packet):
        for priority in sorted(pkt_cbs.keys(), reverse=True):   # ← 降序
            for cb in pkt_cbs[priority]:
                if cb(packet): return                           # ← 阻断（本项目不做）

契约三要素：① 注册表 `dict[packetID, dict[priority, list[cb]]]`；② 分发 **priority 降序**；
③ 回调返回真值 ⇒ 立即 return（阻断）。

⚠ **本项目只取 ①②**：派发链路刻意异步（接收线程零 GIL，整批丢 EventWorkerPool），
  而③要求**同步拿到回调返回值**，二者直接冲突 ⇒ 第 65 轮用户裁定走**方案 A**
  （只加 priority 维度，不加阻断）。**本检查器据此只验 ①②。**

为什么①②必须被机器钉死
----------------------
priority 是**顺序语义**：注册表若退回一维 vector、或快照忘了反向遍历，插件之间
「谁先看到这个包」就会静默改变 —— 没有任何运行时错误，只有难以复现的竞态症状。
std::map 按 key **升序**，漏掉 `rbegin/rend` 即退化为「低优先级先跑」，与契约相反。

四条不变量
---------
  A. REGISTRY_NESTED —— 注册表成员必须是**两层** map 形态：
     `unordered_map<uint32_t, map<int, ...>>`。判据不匹配变量名（抗改名）：
     在外层容器的模板参数里找内层 `map<...int...>`。

  B. SNAPSHOT_DESC —— 快照函数体内必须出现**反向遍历**内层 map 的形态
     （`rbegin()`/`rend()`，或 `reverse_iterator`），且必须同时出现内层 map 的存在性。
     正向遍历（`begin()/end()`）出现在快照的拼接循环里 ⇒ FAIL（顺序反了）。

  C. PRIORITY_PLUMBED —— 三处贯通：① `PyEventHandler` 有 priority 成员 + 存取器；
     ② `registerEventHandler` 收 priority 形参并写进 handler；③ `ConnectInstance`
     的注册函数与 `engine.cpp` 的 C-API 入口都把 priority 透传下去。
     判据落在**形参名/调用实参**上，靠「同名标识符在两侧同时出现」验证贯通。

  D. FLOOR —— 必须真扫到关键三文件 + 至少 N 处 priority 标识符。命中低于地板 ⇒
     扫描面塌了（路径改名/编码问题），此时报 FAIL 而非「0 问题」。

⚠ 一律显式 re.M / 逐行处理：带 ^/$ 的模式漏 M 会永不匹配 ⇒ 输出「0 问题」而实际
  什么都没看（本项目已踩过，见 docs 的 ⑨b 条目）。
⚠ 先剥注释再匹配：本工程注释里大量引用 `priority`/`reverse`，不剥必假阳性。

用法：
    python tools/_audit_priority.py              # 扫真实源码
    python tools/_audit_priority.py --selftest   # 阳性对照
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

EXCLUDE_DIRS = ("include",)

# 关键四文件（契约的 ①②③ 各自落点）
F_WRAPPER = "Python/PythonWrapperCallback.h"
F_HANDLER = "Python/PyEventHandler.h"
F_CONN_H = "Network/ConnectInstance.h"
F_CONN_CPP = "Network/ConnectInstance.cpp"
F_ENGINE = "Python/engine.cpp"          # C-API 入口（.cpp 不在 application 下由 APP 相对）

KEY_FILES = [F_WRAPPER, F_HANDLER, F_CONN_H, F_CONN_CPP, F_ENGINE]

# 地板值
FLOOR_KEY_FILES = 4          # 至少 4 个关键文件存在（engine.cpp 允许缺失但会另报）
FLOOR_PRIORITY_HITS = 8      # 全库 priority 标识符至少出现这么多次

FILE_HINT = "<全库>"

# 外层注册表：unordered_map<uint32_t, map<int, vector<shared_ptr<PyEventHandler>>>>
# 判据：外层模板参数里出现内层 `map<int, ...`（不锚变量名）。
# ⚠ 不能写 `map<[^>]*int[^>]*>`：内层 map 的值是 `vector<shared_ptr<...>>`，其中含 `>`
#   ⇒ [^>]* 到不了 int 之后的 `>`，正则永不匹配（Good 形态被误报 FAIL）。
#   这里改用「先锚外层 unordered_map<uint32_t, 再看紧随的是不是 map<...int」两段式，
#   且内层判定只要求前缀 `map<` 后（允许空白）为 `int`。
RE_REGISTRY = re.compile(
    r"unordered_map\s*<\s*uint32_t\s*,\s*(?:std::)?map\s*<\s*int\b", re.S)
# 反向遍历形态
RE_RBEGIN = re.compile(r"\.rbegin\s*\(\s*\)|\.rend\s*\(\s*\)|reverse_iterator")
# 快照拼接循环里的正向遍历（若出现在快照函数体内且无 rbegin ⇒ 顺序反了）
RE_BEGIN_IT = re.compile(r"\b\w+\.begin\s*\(\s*\)")
RE_SNAPSHOT_FN = re.compile(r"trySnapshotHandlers\s*\(")
RE_REGISTER_FN = re.compile(r"\bregisterEventHandler\s*\(")

# priority 存取器（handler 侧）
RE_SET_PRIORITY = re.compile(r"\bsetPriority\s*\(")
RE_GET_PRIORITY = re.compile(r"\bgetPriority\s*\(")
# priority 形参（函数签名里带 int priority，允许默认值）
RE_PRIORITY_PARAM = re.compile(r"\bint\s+priority\b")
# priority 成员声明（类内：int priority;）
RE_PRIORITY_MEMBER = re.compile(r"^\s*int\s+priority\s*;", re.M)
# C-API 解析格式：PyArg_ParseTuple 里的 "i"（int）
RE_PARSE_WITH_I = re.compile(r'"I\w*\|?\w*i"|"I\w*i"')


def strip_comments(src):
    """剥 // 行注释与 /* */ 块注释。注释里满是 priority/reverse 字样，不剥必假阳性。"""
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return "\n".join(out)


def read(rel):
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8",
                       errors="replace").read()
    except OSError:
        return None


def iter_source_files():
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if fn.lower().endswith((".cpp", ".h", ".hpp", ".cc")):
                # ⚠ 词法归一化为正斜杠：os.path.relpath 在 Windows 上返回
                #   `Python\PyEventHandler.h`，与正斜杠常量比对会永不命中。
                #   （禁用 Path.resolve()：它解析软链/大小写，破坏词法稳定性。）
                rel = os.path.relpath(os.path.join(dirpath, fn), APP)
                yield rel.replace("\\", "/")


def extract_function(src, name_re, def_only=False):
    """按花括号配平抽取匹配 name_re 的函数体（含签名行）。找不到返回 (None, 0)。

    ⚠ def_only=True 时必须命中「定义」而非「调用点」：同名函数会先在调用点出现
      （如 invokeEventHandlers 里先调 trySnapshotHandlers(...)），按第一个命中抽取
      会把**调用行**当函数体，得到空体 ⇒ 假 FAIL（本项目已踩）。
      定义判据 = 命中行不是以 `;` 结尾的调用/声明，且向下能找到配平的 `{`。
    """
    lines = src.splitlines()
    for start, line in enumerate(lines):
        if not name_re.search(line):
            continue
        if def_only:
            # 调用点特征：该行有 `(` 但整行以 `;` 收尾（纯调用/前置声明）
            stripped = line.strip()
            if stripped.endswith(";"):
                continue
            # 形如 `x = foo(` / `return foo(` 也是调用
            if re.search(r"[=(]\s*$", stripped) or re.match(r"^\s*(return|if|while|for)\b", stripped):
                continue
        # 从命中行起找配平
        depth = 0
        begun = False
        body = []
        for i in range(start, len(lines)):
            body.append(lines[i])
            for ch in lines[i]:
                if ch == "{":
                    depth += 1
                    begun = True
                elif ch == "}":
                    depth -= 1
            if begun and depth == 0:
                return "\n".join(body), start + 1
    return None, 0


def check(sources):
    """sources: dict rel -> src（已剥注释）。返回 (findings, stats)。"""
    findings = []
    stats = {"key_files": 0, "priority_hits": 0}

    # ---- 关键文件存在性 ----
    for rel in KEY_FILES:
        if sources.get(rel) is not None:
            stats["key_files"] += 1
    if stats["key_files"] < FLOOR_KEY_FILES:
        findings.append(("FAIL", FILE_HINT, 0,
                         "关键文件只找到 %d/%d 个 ⇒ 扫描面塌了（路径或编码问题）"
                         % (stats["key_files"], len(KEY_FILES))))
        # 关键文件缺失时后续不变量无法判，直接返回（但上面已记 FAIL，不会静默）
        return findings, stats

    # ---- A: 注册表两层形态 ----
    wrapper = sources.get(F_WRAPPER) or ""
    if not RE_REGISTRY.search(wrapper):
        findings.append(("FAIL", F_WRAPPER, 0,
                         "注册表不是两层 map 形态（unordered_map<uint32_t, map<int, ...>>）"
                         " ⇒ priority 维度已丢失（退回一维 vector）"))

    # ---- B: 快照必须降序拼接 ----
    snap_body, snap_ln = extract_function(wrapper, RE_SNAPSHOT_FN, def_only=True)
    if snap_body is None:
        findings.append(("FAIL", F_WRAPPER, 0,
                         "找不到 trySnapshotHandlers ⇒ 扫描面塌了"))
    else:
        has_rev = bool(RE_RBEGIN.search(snap_body))
        if not has_rev:
            findings.append(("FAIL", F_WRAPPER, snap_ln,
                             "快照体内没有反向遍历（rbegin/rend）⇒ priority 顺序反了"
                             "（std::map 升序，契约要求降序）"))
        # 反向遍历存在时，正向遍历允许出现在「累计总数 reserve」里（那是无序遍历）。
        # 但若快照体里**完全没有** rbegin，且明显在用 begin 拼接 ⇒ 已在上面报 FAIL。

    # ---- C: priority 三处贯通 ----
    handler = sources.get(F_HANDLER) or ""
    if not RE_PRIORITY_MEMBER.search(handler):
        findings.append(("FAIL", F_HANDLER, 0,
                         "PyEventHandler 缺少 `int priority;` 成员声明"))
    if not RE_SET_PRIORITY.search(handler):
        findings.append(("FAIL", F_HANDLER, 0,
                         "PyEventHandler 缺少 setPriority 存取器（注册时无处写入）"))
    if not RE_GET_PRIORITY.search(handler):
        findings.append(("FAIL", F_HANDLER, 0,
                         "PyEventHandler 缺少 getPriority 查询接口"))

    # registerEventHandler 必须收 priority 形参
    reg_body, reg_ln = extract_function(wrapper, RE_REGISTER_FN, def_only=True)
    if reg_body is None:
        findings.append(("FAIL", F_WRAPPER, 0,
                         "找不到 registerEventHandler ⇒ 扫描面塌了"))
    else:
        if not RE_PRIORITY_PARAM.search(reg_body):
            findings.append(("FAIL", F_WRAPPER, reg_ln,
                             "registerEventHandler 没有 int priority 形参 ⇒ 无处接收优先级"))
        if not RE_SET_PRIORITY.search(reg_body):
            findings.append(("FAIL", F_WRAPPER, reg_ln,
                             "registerEventHandler 没有把 priority 写进 handler（setPriority）"))

    # ConnectInstance 侧：.h 声明 + .cpp 定义都要有 priority 形参
    conn_h = sources.get(F_CONN_H) or ""
    if not RE_PRIORITY_PARAM.search(conn_h):
        findings.append(("FAIL", F_CONN_H, 0,
                         "ConnectInstance.h 的注册接口没有 int priority 形参"))
    conn_cpp = sources.get(F_CONN_CPP) or ""
    if not RE_PRIORITY_PARAM.search(conn_cpp):
        findings.append(("FAIL", F_CONN_CPP, 0,
                         "ConnectInstance.cpp 的注册实现没有 int priority 形参"))
    # .cpp 必须把 priority 转发进 registerEventHandler（实参,不是形参）
    if conn_cpp and not re.search(r"registerEventHandler\s*\([^;]*priority\s*\)", conn_cpp, re.S):
        findings.append(("FAIL", F_CONN_CPP, 0,
                         "ConnectInstance.cpp 没有把 priority 转发进 registerEventHandler"))

    # engine.cpp：两个带 packet_id 的 C-API 入口必须解析 priority
    engine = sources.get(F_ENGINE) or ""
    if engine:
        # register_protocol_event / register_structured_protocol_event 各须有 int priority
        for fn_name in ("register_protocol_event", "register_structured_protocol_event"):
            body, ln = extract_function(engine, re.compile(r"\b%s\s*\(" % fn_name),
                                        def_only=True)
            if body is None:
                findings.append(("FAIL", F_ENGINE, 0,
                                 "找不到 C-API 入口 %s ⇒ 扫描面塌了" % fn_name))
                continue
            if not RE_PRIORITY_PARAM.search(body):
                findings.append(("FAIL", F_ENGINE, ln,
                                 "%s 没有解析 int priority（PyArg_ParseTuple 缺 i）" % fn_name))
            if not RE_PARSE_WITH_I.search(body):
                findings.append(("FAIL", F_ENGINE, ln,
                                 "%s 的 PyArg_ParseTuple 格式串里没有 i（int）"
                                 "⇒ priority 收不到" % fn_name))
    else:
        findings.append(("FAIL", F_ENGINE, 0, "找不到 engine.cpp ⇒ 扫描面塌了"))

    # ---- D: 地板 ----
    hits = sum(len(re.findall(r"\bpriority\b", s)) for s in sources.values() if s)
    stats["priority_hits"] = hits
    if hits < FLOOR_PRIORITY_HITS:
        findings.append(("FAIL", FILE_HINT, 0,
                         "全库 priority 标识符只有 %d 处（地板 %d）⇒ 扫描面塌了"
                         % (hits, FLOOR_PRIORITY_HITS)))

    return findings, stats


# ---- 阳性对照素材 ---------------------------------------------------------
# GOOD 模拟通过改造后的真实形态（嵌套注册表 + 降序快照 + 三处贯通）。

GOOD_WRAPPER = """
void registerEventHandler(uint32_t sid, PyEventHandler handler, int priority = 0) {
    std::unique_lock<std::shared_mutex> lock(m_mtx);
    handler.setPacketId(sid);
    handler.setPriority(priority);
    eventHandlers[sid][priority].push_back(std::make_shared<PyEventHandler>(std::move(handler)));
}
bool trySnapshotHandlers(uint32_t sid, std::vector<std::shared_ptr<PyEventHandler>>& dst) const {
    dst.clear();
    std::shared_lock<std::shared_mutex> lock(m_mtx);
    auto it = eventHandlers.find(sid);
    if (it == eventHandlers.end() || it->second.empty()) return false;
    size_t total = 0;
    for (const auto& kv : it->second) total += kv.second.size();
    dst.reserve(total);
    for (auto git = it->second.rbegin(); git != it->second.rend(); ++git) {
        const auto& group = git->second;
        dst.insert(dst.end(), group.begin(), group.end());
    }
    return !dst.empty();
}
std::unordered_map<uint32_t, std::map<int, std::vector<std::shared_ptr<PyEventHandler>>>> eventHandlers;
"""

GOOD_HANDLER = """
class PyEventHandler {
public:
    void setPriority(int p) { priority = p; }
    int getPriority() const { return priority; }
private:
    int priority;
};
"""

GOOD_CONN_H = """
class ConnectInstance {
    void RegisterReceiveCallBack(uint32_t id, PyObject* callback, bool, int priority = 0);
};
"""

GOOD_CONN_CPP = """
void ConnectInstance::RegisterReceiveCallBack(uint32_t id, PyObject* callback, bool is_kernel, int priority) {
    m_event_wrapper->registerEventHandler(id, PyEventHandler(callback, is_kernel), priority);
}
"""

GOOD_ENGINE = """
static PyObject* register_protocol_event(PyObject* self, PyObject* args) {
    int priority = 0;
    if (!PyArg_ParseTuple(args, "IOO|i", &packet_id, &callback, &is_kernel, &priority)) return NULL;
    conn->RegisterReceiveCallBack(packet_id, callback, is_kernel_c, priority);
    Py_RETURN_NONE;
}
static PyObject* register_structured_protocol_event(PyObject* self, PyObject* args) {
    int priority = 0;
    if (!PyArg_ParseTuple(args, "IO|pi", &packet_id, &callback, &is_kernel, &priority)) return NULL;
    conn->RegisterStructuredReceiveCallBack(packet_id, callback, is_kernel != 0, priority);
    Py_RETURN_NONE;
}
"""


def mk_sources(**over):
    base = {
        F_WRAPPER: GOOD_WRAPPER,
        F_HANDLER: GOOD_HANDLER,
        F_CONN_H: GOOD_CONN_H,
        F_CONN_CPP: GOOD_CONN_CPP,
        F_ENGINE: GOOD_ENGINE,
    }
    base.update(over)
    return base


# 缺陷形态（撤掉支持必须转 FAIL）
BAD_REGISTRY_1D = GOOD_WRAPPER.replace(
    "std::unordered_map<uint32_t, std::map<int, std::vector<std::shared_ptr<PyEventHandler>>>> eventHandlers;",
    "std::unordered_map<uint32_t, std::vector<std::shared_ptr<PyEventHandler>>> eventHandlers;")

BAD_ASC = GOOD_WRAPPER.replace(
    "for (auto git = it->second.rbegin(); git != it->second.rend(); ++git) {",
    "for (auto git = it->second.begin(); git != it->second.end(); ++git) {")

BAD_NO_MEMBER = GOOD_HANDLER.replace("    int priority;\n", "")

BAD_NO_PARAM = GOOD_WRAPPER.replace(
    "void registerEventHandler(uint32_t sid, PyEventHandler handler, int priority = 0) {",
    "void registerEventHandler(uint32_t sid, PyEventHandler handler) {")

BAD_NO_FORWARD = GOOD_CONN_CPP.replace(
    "m_event_wrapper->registerEventHandler(id, PyEventHandler(callback, is_kernel), priority);",
    "m_event_wrapper->registerEventHandler(id, PyEventHandler(callback, is_kernel));")

BAD_ENGINE_NO_I = GOOD_ENGINE.replace('"IOO|i"', '"IOO"').replace(
    '"IO|pi"', '"IO|p"')

# 检查器自身的坑（⑨c）：同名函数的**调用点**先于定义出现。
# 若抽取器不区分定义/调用，会把调用行当函数体 ⇒ 空体 ⇒ 假 FAIL。
# 这里构造「调用点在前、定义在后」的形态，要求仍判 PASS（0 FAIL）。
GOOD_CALLSITE_FIRST = """
void invokeEventHandlers(uint32_t sid, const std::string& data) {
    thread_local std::vector<std::shared_ptr<PyEventHandler>> t_snapshot;
    if (!trySnapshotHandlers(sid, t_snapshot)) return;
    invokeHandlersSnapshot(t_snapshot, std::make_shared<const std::string>(data));
}
""" + GOOD_WRAPPER


def selftest():
    bad = 0
    total = 0

    def run(label, srcs, want_fail):
        nonlocal bad, total
        total += 1
        findings, stats = check(srcs)
        n_fail = len([x for x in findings if x[0] == "FAIL"])
        ok = (n_fail > 0) == want_fail
        print("  %s  %-36s FAIL=%d(want %s)"
              % ("PASS" if ok else "FAIL", label, n_fail, ">0" if want_fail else "0"))
        if not ok:
            bad += 1
            for lv, rel, ln, msg in findings:
                print("        %s:%d %s" % (rel, ln, msg))

    run("改造后形态（正当实现）", mk_sources(), False)
    run("注册表退回一维（priority 维度丢失）", mk_sources(**{F_WRAPPER: BAD_REGISTRY_1D}), True)
    run("快照升序遍历（顺序反了）", mk_sources(**{F_WRAPPER: BAD_ASC}), True)
    run("handler 缺 priority 成员", mk_sources(**{F_HANDLER: BAD_NO_MEMBER}), True)
    run("注册函数缺 priority 形参", mk_sources(**{F_WRAPPER: BAD_NO_PARAM}), True)
    run("ConnectInstance 未转发 priority", mk_sources(**{F_CONN_CPP: BAD_NO_FORWARD}), True)
    run("engine C-API 格式串缺 i", mk_sources(**{F_ENGINE: BAD_ENGINE_NO_I}), True)
    # 关键文件缺失 ⇒ 必须 FAIL（扫描面塌了）
    run("关键文件缺失（扫描面塌陷）",
        mk_sources(**{F_WRAPPER: None, F_HANDLER: None}), True)
    # ⑨c 检查器自身健壮性：调用点先于定义时不得误报
    run("调用点先于定义（抽取器须认定义）",
        mk_sources(**{F_WRAPPER: GOOD_CALLSITE_FIRST}), False)

    print("自检：%d/%d 通过" % (total - bad, total))
    return 1 if bad else 0


def report(findings, stats):
    print("=" * 72)
    print("事件优先级维度审计（M16，方案 A：只加 priority，不含阻断）")
    print("=" * 72)
    print("关键文件：%d/%d｜全库 priority 标识符：%d 处（地板 %d）"
          % (stats.get("key_files", 0), len(KEY_FILES),
             stats.get("priority_hits", 0), FLOOR_PRIORITY_HITS))
    print("契约来源：ToolDelta internal/packet_handler.py:14-88（①②；③阻断本项目不做）")
    print("=" * 72)

    fails = [x for x in findings if x[0] == "FAIL"]
    warns = [x for x in findings if x[0] == "WARN"]

    for lv, rel, ln, msg in findings:
        loc = "%s:%d" % (rel, ln) if ln else rel
        print("  %-4s %-40s %s" % (lv, loc, msg))

    print("-" * 72)
    print("FAIL=%d  WARN=%d" % (len(fails), len(warns)))
    if not findings:
        print("全部检查通过。")
    return 1 if fails else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()

    sources = {}
    for rel in iter_source_files():
        s = read(rel)
        if s is not None:
            sources[rel] = strip_comments(s)
    findings, stats = check(sources)
    return report(findings, stats)


if __name__ == "__main__":
    sys.exit(main())
