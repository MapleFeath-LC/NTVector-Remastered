# -*- coding: utf-8 -*-
"""事件派发链路「批量提交已接线」审计（第 79 轮）。

为什么需要这个检查器
------------------
第 79 轮给 EventWorkerPool 增加了批量入队（submitBatch）并把
ProtocolBatchDispatchTask 改成「单监听者走单发 / 多监听者走批量」的两路分流。
这类改动的失效方式是**静默**的，没有任何运行时错误：

  ① **有实现但没接线**（本工程反复踩过的坑）：submitBatch 写在池里，
     调用点却仍是逐个 handler 提交 ⇒ 优化实际不存在，测量也不报错。
  ② **丢了接力唤醒**：批量提交刻意只唤醒**一个**工作线程，靠 run() 里
     「取出任务后队列非空就再唤醒一个」来摊平其余任务。少了这一句，
     批量入队的第 2..N 个任务会**积压到下一次提交才被处理** ——
     表现为事件延迟偶发变大，而不是丢事件，极难归因。
  ③ **空壳中间层复活**：ProtocolEventWorker 曾是「每 handler 一个线程」的
     所有者，线程模型换成共享池后它退化为纯转发空壳（每 handler 白白多一次
     new/delete）。它是被**删除**的，回退它会无声地把每次提交绕一层。
  ④ **逐个提交的旧形态复活**：`submitShared` 已随批量改造删除；
     它若重新出现，说明有人把调用点改回了「每个 handler 各提交一次」。

⚠ 本检查器**只判接线形态**，不判性能 —— 性能数字由 tools/event_pool_bench.sh
  产出（那是基准，不是断言）。

七条不变量
---------
  A. WORKER_REMOVED —— PyEventHandler.h 不得再出现 ProtocolEventWorker 标识符。
  B. POOL_HAS_BATCH —— EventWorkerPool.h 必须定义 size_t submitBatch(...)。
  C. RELAY_WAKE     —— EventWorkerPool::run() 必须含接力唤醒：
                       `if (!m_tasks.empty()) { m_cv.notify_one(); }`。
                       这是 B 的前置条件，缺了就有任务积压。
  D. BATCH_PLUMBED  —— ProtocolBatchDispatchTask 里必须**同时**出现
                       `EventWorkerPool::instance().submitBatch(`（多监听者路径）
                       与 `EventWorkerPool::instance().submit(`（单监听者路径）。
  E. NO_OLD_SUBMIT  —— 同一结构体里不得再出现 `submitShared`（旧逐个提交形态）。
  F. ENGINE_SPLIT   ——（第 88 轮补）engine.cpp 的 trigger_event 是**另一条**独立的
                       批量派发落点（engine 事件：每 tick / 每实体 / 每包，比协议包
                       那条更热）。它与 D 同款分流，也必须同时出现 submitBatch
                       （多监听者）与 submit（单监听者）两条接线，且不得回退成
                       submitShared。⚠ 两条落点都要查：只查一条的话，另一条回退
                       成逐次提交不会有任何检查器发现。
  G. NO_GIL_FASTPATH ——（第 100 轮补）派发前的「有无监听者」判定必须有一条**不需要
                       GIL** 的快路径，且必须前置于 PyGILState_Ensure()。否则每次
                       触发（每 tick / 每实体 / 每包）即使无人监听也要付一次 GIL
                       进出。四条子断言：
                         G1 engine.cpp 必须定义 extern "C" bool engine_no_handlers_fast(...)
                         G2 handler_table_version 必须是 std::atomic（回退成非原子
                            就是「无 GIL 读 + 并发写」的数据竞争）
                         G3 快路径函数体内必须比较**表版本**（只比事件名指针会复用
                            陈旧结论 ⇒ 静默丢事件）
                         G4 engine_wrapper.h 里「if (engine_no_handlers_fast(...)) return;」
                            紧跟 PyGILState_Ensure() 的形态至少 5 处（触发重载）


⚠ 一律先剥注释再匹配：本工程注释里大量引用这些标识符（本文件自己就写了
  一堆），不剥必假阳性。剥注释实现与 _audit_priority.py 同款。

用法：
    python tools/_audit_event_dispatch.py              # 扫真实源码
    python tools/_audit_event_dispatch.py --selftest   # 阳性对照
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

F_POOL = "Python/EventWorkerPool.h"
F_HANDLER = "Python/PyEventHandler.h"
F_WRAPPER = "Python/PythonWrapperCallback.h"
F_ENGINE = "Python/engine.cpp"       # engine 事件（trigger_event）的批量落点
F_EW = "Python/engine_wrapper.h"     # trigger* 重载（第 100 轮：无 GIL 快路径落点）

KEY_FILES = [F_POOL, F_HANDLER, F_WRAPPER, F_ENGINE, F_EW]

# 地板：关键文件至少命中这么多个（少了说明扫描面塌了：路径改名/编码问题）
FLOOR_KEY_FILES = 5

# 被删掉的空壳中间层标识符（回退它即 FAIL）
RE_DEAD_WORKER = re.compile(r"\bProtocolEventWorker\b")
# 旧逐个提交形态（回退它即 FAIL）
RE_OLD_SUBMIT = re.compile(r"\bsubmitShared\b")
# 池的批量入口定义（形如 `size_t submitBatch(std::vector<...> tasks) {`）
RE_SUBMIT_BATCH_DEF = re.compile(r"\bsize_t\s+submitBatch\s*\(")
# 批量的接线点（含 Batch 后缀，故与下面的单发式不冲突）
RE_CALL_BATCH = re.compile(r"EventWorkerPool::instance\(\)\s*\.\s*submitBatch\s*\(")
# 单发的接线点（`.submit(` 后面紧跟左括号，不会误命中 `.submitBatch(`）
RE_CALL_SINGLE = re.compile(r"EventWorkerPool::instance\(\)\s*\.\s*submit\s*\(")
# 接力唤醒：`if (!m_tasks.empty())` 紧跟 `m_cv.notify_one();`
# ⚠ 第 101 轮给该判定加过「且确有线程空闲」的短路（无空闲者时 notify 是纯内核开销）：
#   语义不变（忙碌线程回到循环顶部会自行看到队列非空），故允许 `!m_tasks.empty()`
#   后面再跟一个 && 条件。只放宽这一处，仍是「取出任务后队列非空就唤醒一个」的意思。
RE_RELAY_WAKE = re.compile(
    r"if\s*\(\s*!\s*m_tasks\s*\.\s*empty\s*\(\s*\)\s*(?:&&[^\n]*?)?\s*\)\s*\{\s*"
    r"m_cv\s*\.\s*notify_one\s*\(\s*\)\s*;", re.S)
# 批量派发结构体
RE_BATCH_STRUCT = re.compile(r"\bstruct\s+ProtocolBatchDispatchTask\b")
# engine 事件派发的**定义**行（声明在 engine.h，故不会误命中；也不匹配
# trigger_event_with_args —— 那个名字后面直接跟 '(' 的不是 'trigger_event'）。
RE_TRIGGER_EVENT_DEF = re.compile(r"\bvoid\s+trigger_event\s*\(")

# ---- G：第 100 轮「无 GIL 的事件存在性快路径」----
# `extern "C" bool engine_no_handlers_fast(const char* ...)` 的定义
RE_FAST_DEF = re.compile(r"extern\s+\"C\"\s+bool\s+engine_no_handlers_fast\s*\(")
# 版本号必须是原子量（回退成非原子 = 无 GIL 读 + 并发写 = 数据竞争）
RE_VERSION_ATOMIC = re.compile(r"std::atomic\s*<\s*uint64_t\s*>\s+handler_table_version\b")
# 快路径判定里必须比较**表版本**（只比指针会复用陈旧结论 ⇒ 静默丢事件）
RE_FAST_VERSION_LOAD = re.compile(r"handler_table_version\s*\.\s*load\s*\(")
# 快路径前置于取 GIL：`if (engine_no_handlers_fast(...)) return;` 紧跟 Ensure
RE_FAST_BEFORE_GIL = re.compile(
    r"if\s*\(\s*engine_no_handlers_fast\s*\([^;]*?\)\s*\)\s*return\s*;\s*"
    r"PyGILState_STATE\s+\w+\s*=\s*PyGILState_Ensure\s*\(\s*\)\s*;", re.S)
# 触发重载里至少这么多处前置快路径
FAST_CALL_FLOOR = 5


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
        return io.open(os.path.join(APP, rel), encoding="utf-8",
                       errors="replace").read()
    except OSError:
        return None


def extract_braced_block(src, name_re):
    """按花括号配平抽取匹配 name_re 的那一段（含起始行）。找不到返回 (None, 0)。

    与 _audit_priority.py 的 extract_function 同路数，但起点允许是
    `class/struct` 声明行（那种行不以 ';' 收尾，天然不会被调用点混淆）。
    """
    lines = src.splitlines()
    for start, line in enumerate(lines):
        if not name_re.search(line):
            continue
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
    """sources: dict rel -> 已剥注释的源码。返回 (findings, stats)。"""
    findings = []
    stats = {"key_files": 0}

    for rel in KEY_FILES:
        if sources.get(rel) is not None:
            stats["key_files"] += 1
    if stats["key_files"] < FLOOR_KEY_FILES:
        findings.append(("FAIL", "<关键文件>", 0,
                         "关键文件只找到 %d/%d 个 ⇒ 扫描面塌了（路径或编码问题）"
                         % (stats["key_files"], len(KEY_FILES))))
        return findings, stats

    pool = sources.get(F_POOL) or ""
    handler = sources.get(F_HANDLER) or ""

    # ---- A: 空壳中间层不得复活 ----
    hit = RE_DEAD_WORKER.search(handler)
    if hit:
        findings.append(("FAIL", F_HANDLER, 0,
                         "ProtocolEventWorker 复活了 —— 该空壳类已在第 79 轮删除"
                         "（每 handler 白白多一次 new/delete 的纯转发层）"))

    # ---- B: 池必须提供批量入口 ----
    if not RE_SUBMIT_BATCH_DEF.search(pool):
        findings.append(("FAIL", F_POOL, 0,
                         "EventWorkerPool 缺少 `size_t submitBatch(...)` 定义"
                         " ⇒ 批量入队已丢失"))

    # ---- C: 接力唤醒必须在 ----
    if not RE_RELAY_WAKE.search(pool):
        findings.append(("FAIL", F_POOL, 0,
                         "run() 缺少接力唤醒（`if (!m_tasks.empty()) { m_cv.notify_one(); }`）"
                         " ⇒ 批量提交只唤醒一个线程，其余任务会积压到下一次提交"))

    # ---- D/E: 批量派发结构体的接线形态 ----
    body, ln = extract_braced_block(handler, RE_BATCH_STRUCT)
    if body is None:
        findings.append(("FAIL", F_HANDLER, 0,
                         "找不到 struct ProtocolBatchDispatchTask（应用层批量派发的落点）"))
    else:
        if RE_OLD_SUBMIT.search(body):
            findings.append(("FAIL", F_HANDLER, ln,
                             "ProtocolBatchDispatchTask 里又出现了 submitShared"
                             "（第 79 轮已随批量改造删除的旧逐个提交形态）"))
        if not RE_CALL_BATCH.search(body):
            findings.append(("FAIL", F_HANDLER, ln,
                             "ProtocolBatchDispatchTask 没有调用 submitBatch"
                             " ⇒「有实现但未接线」，批量优化实际不存在"))
        if not RE_CALL_SINGLE.search(body):
            findings.append(("FAIL", F_HANDLER, ln,
                             "ProtocolBatchDispatchTask 缺少单监听者单发路径"
                             "（`EventWorkerPool::instance().submit(`）—— 实测 N==1 时"
                             "批量反而慢约 1.2μs，必须分流"))

    # ---- F: engine 事件派发（另一条落点）必须同款分流 ----
    engine = sources.get(F_ENGINE) or ""
    if not engine:
        findings.append(("FAIL", F_ENGINE, 0, "读不到 engine.cpp ⇒ 扫描面塌了"))
    else:
        ebody, eln = extract_braced_block(engine, RE_TRIGGER_EVENT_DEF)
        if ebody is None:
            findings.append(("FAIL", F_ENGINE, 0,
                             "找不到 trigger_event 的函数定义（engine 事件的统一派发入口）"))
        else:
            if RE_OLD_SUBMIT.search(ebody):
                findings.append(("FAIL", F_ENGINE, eln,
                                 "trigger_event 里又出现了 submitShared"
                                 "（旧逐个提交形态）"))
            if not RE_CALL_BATCH.search(ebody):
                findings.append(("FAIL", F_ENGINE, eln,
                                 "trigger_event 没有多监听者批量路径"
                                 "（`EventWorkerPool::instance().submitBatch(`）"
                                 " ⇒ 回退成逐次 submit，N>=2 时提交成本线性增长"))
            if not RE_CALL_SINGLE.search(ebody):
                findings.append(("FAIL", F_ENGINE, eln,
                                 "trigger_event 缺少 N==1 单发路径"
                                 "（`EventWorkerPool::instance().submit(`）—— 实测 N==1 时"
                                 "批量反而慢约 1.2μs，必须分流"))

    # ---- G: 无 GIL 的事件存在性快路径（第 100 轮）----
    wrapper = sources.get(F_EW) or ""
    if not wrapper:
        findings.append(("FAIL", F_EW, 0, "读不到 engine_wrapper.h ⇒ 扫描面塌了"))
    else:
        # G4：快路径必须前置于取 GIL（触发重载里至少 FAST_CALL_FLOOR 处）
        n_fast = len(RE_FAST_BEFORE_GIL.findall(wrapper))
        if n_fast < FAST_CALL_FLOOR:
            findings.append(("FAIL", F_EW, 0,
                             "只有 %d 处「engine_no_handlers_fast(...) 紧跟 "
                             "PyGILState_Ensure()」（应 ≥ %d）⇒ 触发重载的 GIL 快路径"
                             "被删除或挪到 Ensure 之后，无人监听时仍要付一次 GIL 进出"
                             % (n_fast, FAST_CALL_FLOOR)))

    if engine:
        # G1：快路径函数必须存在
        fbody, fln = extract_braced_block(engine, RE_FAST_DEF)
        if fbody is None:
            findings.append(("FAIL", F_ENGINE, 0,
                             "找不到 engine_no_handlers_fast 的定义"
                             " ⇒ 无 GIL 快路径已丢失"))
        elif not RE_FAST_VERSION_LOAD.search(fbody):
            # G3：必须比较表版本
            findings.append(("FAIL", F_ENGINE, fln,
                             "engine_no_handlers_fast 未比较 "
                             "handler_table_version.load(...) ⇒ 版本变更后会复用陈旧的"
                             "否定结论（静默丢事件）"))
        # G2：版本号必须是原子量
        if not RE_VERSION_ATOMIC.search(engine):
            findings.append(("FAIL", F_ENGINE, 0,
                             "handler_table_version 不再是 std::atomic<uint64_t> "
                             "⇒ 无 GIL 读 + 并发写 = 数据竞争"))

    return findings, stats


def load_sources():
    out = {}
    for rel in KEY_FILES:
        raw = read(rel)
        out[rel] = None if raw is None else strip_comments(raw)
    return out


def run_real():
    sources = load_sources()
    findings, stats = check(sources)
    for lvl, f, ln, msg in findings:
        print("[%s] %s:%d  %s" % (lvl, f, ln, msg))
    n_fail = sum(1 for x in findings if x[0] == "FAIL")
    print("---- event_dispatch 审计：关键文件 %d/%d，FAIL = %d ----"
          % (stats["key_files"], len(KEY_FILES), n_fail))
    return 1 if n_fail else 0


# ------------------------------------------------------------
# 阳性对照：每条不变量各做一个突变，必须都能报 FAIL；
# 未突变的原始语料必须 0 FAIL（否则说明有假阳性）。
# ------------------------------------------------------------
def _mutations(sources):
    pool_src = sources[F_POOL] or ""
    handler_src = sources[F_HANDLER] or ""
    engine_src = sources[F_ENGINE] or ""
    wrapper_src = sources[F_EW] or ""

    def with_handler(text):
        s = dict(sources)
        s[F_HANDLER] = text
        return s

    def with_pool(text):
        s = dict(sources)
        s[F_POOL] = text
        return s

    def with_engine(text):
        s = dict(sources)
        s[F_ENGINE] = text
        return s

    def with_wrapper(text):
        s = dict(sources)
        s[F_EW] = text
        return s

    muts = []

    # A: 复活空壳中间层（在文件里插一行类定义即可触发）
    muts.append(("A 复活 ProtocolEventWorker",
                 with_handler("class ProtocolEventWorker { public: void x(); };\n" + handler_src)))

    # B: 删掉池的 submitBatch 定义
    muts.append(("B 删除 submitBatch 定义",
                 with_pool(RE_SUBMIT_BATCH_DEF.sub("size_t submit_BATCH_GONE(", pool_src))))

    # C: 删掉接力唤醒
    relay_hit = RE_RELAY_WAKE.search(pool_src)
    if relay_hit:
        mutated_pool = pool_src[:relay_hit.start()] + "/* relay removed */" + pool_src[relay_hit.end():]
    else:
        mutated_pool = pool_src
    muts.append(("C 删除接力唤醒", with_pool(mutated_pool)))

    # D: 删掉批量接线点
    muts.append(("D 删除 submitBatch 调用",
                 with_handler(RE_CALL_BATCH.sub("EventWorkerPool::instance().NOT_CALLED(", handler_src))))

    # E: 把旧逐个提交形态塞回结构体内部
    muts.append(("E 复活 submitShared",
                 with_handler(handler_src.replace(
                     "struct ProtocolBatchDispatchTask {",
                     "struct ProtocolBatchDispatchTask {\n"
                     "    void _mutant() { submitShared(); }", 1))))

    # F: 删掉 engine 的多监听者批量接线点
    muts.append(("F 删除 engine 批量接线",
                 with_engine(RE_CALL_BATCH.sub(
                     "EventWorkerPool::instance().NOT_CALLED(", engine_src))))

    # G: 删掉 engine 的 N==1 单发接线点
    muts.append(("G 删除 engine 单发接线",
                 with_engine(RE_CALL_SINGLE.sub(
                     "EventWorkerPool::instance().NOT_CALLED(", engine_src))))

    # ---- H1..H4：不变量 G（无 GIL 快路径）的四条子断言，各一个阳性对照 ----

    # H1: 删掉快路径函数定义
    muts.append(("H1 删除 engine_no_handlers_fast 定义",
                 with_engine(RE_FAST_DEF.sub("extern \"C\" bool fast_GONE(",
                                             engine_src))))

    # H2: 版本号回退成非原子（无 GIL 读 + 并发写 = 数据竞争）
    muts.append(("H2 handler_table_version 回退成非原子",
                 with_engine(engine_src.replace(
                     "std::atomic<uint64_t> handler_table_version",
                     "uint64_t handler_table_version"))))

    # H3: 快路径不再比较表版本（只比指针 ⇒ 复用陈旧否定结论）
    # ⚠ 该串在 engine.cpp 出现**两次**（has_handlers_for 与 engine_no_handlers_fast）。
    #    必须全局替换 —— 若用 replace(..., 1) 会命中**先出现的** has_handlers_for，
    #    变异打不中目标，看起来像 G3 判据没有检测力（第 96 轮的教训）。
    muts.append(("H3 快路径去掉表版本比较",
                 with_engine(engine_src.replace(
                     "handler_table_version.load(std::memory_order_acquire)",
                     "0ULL"))))

    # H4: 删掉 wrapper 里全部 trigger 重载的 GIL 快路径
    muts.append(("H4 删除 trigger 重载的 GIL 快路径",
                 with_wrapper(RE_FAST_BEFORE_GIL.sub(
                     "PyGILState_STATE gstate = PyGILState_Ensure();",
                     wrapper_src))))

    return muts


def run_selftest():
    sources = load_sources()
    base_findings, base_stats = check(sources)
    base_fails = [x for x in base_findings if x[0] == "FAIL"]

    ok = 0
    bad = 0

    if base_fails:
        bad += 1
        print("[BAD ] 原始语料出现假阳性 FAIL = %d" % len(base_fails))
        for lvl, f, ln, msg in base_fails:
            print("        %s:%d %s" % (f, ln, msg))
    else:
        ok += 1
        print("[ OK ] 原始语料 0 FAIL（无假阳性），关键文件 %d/%d"
              % (base_stats["key_files"], len(KEY_FILES)))

    for name, mut_sources in _mutations(sources):
        findings, _ = check(mut_sources)
        got = [x for x in findings if x[0] == "FAIL"]
        if got:
            ok += 1
            print("[ OK ] 阳性对照「%s」→ 报出 %d 条 FAIL" % (name, len(got)))
        else:
            bad += 1
            print("[BAD ] 阳性对照「%s」→ 未报 FAIL（检查器对该突变失明）" % name)

    print("---- selftest：OK=%d BAD=%d ----" % (ok, bad))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return run_selftest()
    return run_real()


if __name__ == "__main__":
    sys.exit(main())
