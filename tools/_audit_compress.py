# -*- coding: utf-8 -*-
"""压缩算法分发审计（M6）：NetworkSettings 下发的 4 种算法必须各自有**具名分支**。

为什么需要这个检查器
------------------
`CallbackManager::onNetworkSetting` 是整条接收链的**总闸门**：它在 LoginPacket 之前
确定 m_algorithm（ConnectInstance 的多态解压器）。四种算法的线格式**互不兼容**：

    0       Flate   ：逐消息 raw deflate，带 0x00/0xFF 标识字节
    1       Snappy  ：裸 Snappy block（无标识字节）
    2       NetEase ：跨消息持久 deflate（无标识字节，Z_SYNC_FLUSH）
    0xffff  None    ：完全不压缩，包体即明文

契约由三份外部实现交叉验证（FFM / nemc / neomega 的 compression_const.go 完全一致）。

**原缺陷**（第 64 轮修复）：分发链原先只有 0 与 2 两个分支，其余一律
「打 WARN 后静默降级为 ZlibCompress」。若服务端下发 0xffff(None)，对端发来的是
**明文**，却被当 raw deflate 送进 inflate ⇒ 全部包解压失败被丢弃，症状是「一连上
就掉线，日志里刷满解压失败」。**静默降级**本身也是缺陷：调用方无从知道解压器选错了。

四条不变量
---------
  A. NAMED_BRANCH —— 分发点必须对 4 个算法 ID（0/1/2/0xffff）**各有一条具名分支**，
     且每条分支构造**不同的**类型。判据不匹配类型名（抗改名）：抽取形如
     `<cond> == <值>` 后接 `make_unique<X>` / `new X` 的配对，要求 4 个值各出现一次
     且 X 两两不同。

  B. NO_SILENT_FALLBACK —— 兜底分支（else）里**不得**出现「WARN/Warning 等级 + 构造
     一个正常算法且无 ERROR 级日志」的组合。允许兜底存在（未知值不能崩），但必须
     同时具备 ERROR 级日志，表明「这是异常路径」。

  C. DERIVED_TYPES_EXIST —— 分发点引用的每个算法类型，必须能在工程里找到**定义**
     （`class X : public ZlibCompress`）。防止分发写了但类不存在（链接期才炸）。

  D. FLOOR —— 必须至少扫到 N 条算法分支 + N 个派生类。命中数低于地板 ⇒ 扫描面塌了
     （路径改名/编码问题），此时报 FAIL 而不是「0 问题」。

⚠ 正则一律显式 re.M / 逐行处理；带 ^/$ 的模式漏 M 会永不匹配 ⇒ 输出「0 问题」而
  实际什么都没看（本项目已踩过，见 docs 的 ⑨b 条目）。
⚠ 先剥注释再匹配：本文件所在目录的注释里就大量引用 `0xffff`/`Snappy` 等字样，
  不剥会把**承重注释**报成分支（假阳性）。

用法：
    python tools/_audit_compress.py              # 扫真实源码
    python tools/_audit_compress.py --selftest   # 阳性对照
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

EXCLUDE_DIRS = ("include",)

# 分发点（唯一）：NetworkSettings 处理器
DISPATCH_FILE = "Core/CallbackManager.cpp"
DISPATCH_FN = "onNetworkSetting"
# 算法类型必须派生自它
BASE_CLASS = "ZlibCompress"

# 期望的算法 ID 与其语义名（仅用于报告，判据不依赖名字）
EXPECTED_IDS = [
    ("0", "Flate"),
    ("1", "Snappy"),
    ("2", "NetEase"),
    ("0xffff", "None"),
]

# 至少能扫到 4 条分支、3 个派生类定义（ZlibStreamCompressor / NoneCompress / SnappyCompress）
FLOOR_BRANCHES = 4
FLOOR_TYPES = 3

# 「全库」范围问题（如派生类总数）的伪文件标签
FILE_HINT = "<全库>"

RE_BRANCH_IF = re.compile(r"\bif\s*\(([^)]*?)\)\s*\{?")
RE_MAKE = re.compile(r"\bmake_unique\s*<\s*([A-Za-z_]\w*)\s*>|\bnew\s+([A-Za-z_]\w*)\s*[\(\{]")
RE_DERIVED = re.compile(
    r"\bclass\s+([A-Za-z_]\w*)\s*(?::[^\{]*?)?\bpublic\s+" + BASE_CLASS + r"\b"
)

# 非派生但**合法**的算法类型：基类自身（算法 0 就是它）。
# 它不是一个「派生类」，但分发点引用它是正确的 ⇒ 类型存在性检查须放行。
BASE_ITSELF = {BASE_CLASS}


def strip_comments(src):
    """剥 // 行注释与 /* */ 块注释。承重注释里满是 0xffff / Snappy 字样，不剥必假阳性。"""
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


def iter_source_files():
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if fn.lower().endswith((".cpp", ".h", ".hpp", ".cc")):
                # ⚠ 必须词法归一化为正斜杠：os.path.relpath 在 Windows 上返回
                #   `Core\CallbackManager.cpp`，与用正斜杠写的常量比对会永不命中
                #   ⇒ 「分发点文件不存在」的假 FAIL。（禁用 Path.resolve()：它会解析
                #   软链/大小写，破坏词法归一化的稳定性。）
                rel = os.path.relpath(os.path.join(dirpath, fn), APP)
                yield rel.replace("\\", "/")


# 具名常量 → 数值。分发点用的是 NetworkSettings.h 的 constexpr 名，不是裸数字；
# 只认数字会把「合法实现」判成缺分支（历史误报）。映射须与 NetworkSettings.h 一致。
ID_ALIASES = {
    "compressionalgorithmzlib": "0",
    "compressionalgorithmzlib": "0",
    "compressionalgorithmsnappy": "1",
    "compressionalgorithmzlibstream": "2",
    "compressionalgorithmnone": "0xffff",
}


def find_branches(src):
    """返回 [(id_str, type_name, lineno)]。判据：同一行或随后 3 行内出现类型构造。"""
    lines = src.splitlines()
    found = []
    for ln, line in enumerate(lines, 1):
        for m in RE_BRANCH_IF.finditer(line):
            cond = m.group(1)
            # 条件里必须出现一个算法 ID（裸数字，或 NetworkSettings.h 里的具名常量）
            idm = re.search(r"(0x[0-9a-fA-F]+|\b\d+\b)", cond)
            if idm:
                val = idm.group(1).lower()
            else:
                vm = re.search(r"\bCompressionAlgorithm\w*", cond, re.I)
                if not vm:
                    continue
                val = ID_ALIASES.get(vm.group(0).lower())
                if val is None:
                    continue
            if "==" not in cond:
                continue
            # 在随后 6 行里找类型构造
            window = "\n".join(lines[ln - 1: ln + 6])
            tm = RE_MAKE.search(window)
            if tm:
                found.append((val, tm.group(1) or tm.group(2), ln))
    return found


def find_derived_types(sources):
    out = {}
    for rel, src in sources.items():
        if src is None:
            continue
        for m in RE_DERIVED.finditer(src):
            out[m.group(1)] = rel
    return out


def extract_function(src, name):
    """按花括号配平抽取 `name` 的函数体（含签名行），返回 (text, start_line)。

    ⚠ 本工程存在返回类型与函数名分行、参数列表跨多行的签名，因此先定位
      `name(` 出现处，再向下找到第一个 `{` 开始配平。
    ⚠ 找不到返回 (None, 0) —— 调用方须把这种情况报成 FAIL（扫描面塌了），
      而不是静默放过。
    """
    lines = src.splitlines()
    start = None
    for i, line in enumerate(lines):
        if re.search(r"\b" + re.escape(name) + r"\s*\(", line):
            start = i
            break
    if start is None:
        return None, 0

    # 从签名行起找第一个 '{'，然后配平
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


def has_error_log_in_else(func_body):
    """检查**分发函数体内**最后那条 else（兜底分支）里是否有 ERROR 级日志。

    判据：取函数体内最后一条 `else`（跳过 `else if`），其后的 30 行内须出现 ERROR 级日志。
    ⚠ 必须限定在分发函数体内：整个 .cpp 文件里有大量无关的 else（实测 CallbackManager.cpp
      有一处 1491 行的 else），不限定就会把别处的 else 当兜底 ⇒ 假 FAIL。
    ⚠ 只看最后一条 else：中间的 `else if` 是正常分支，算进来会掩盖「兜底静默」缺陷。
    """
    if not func_body:
        return False, 0
    lines = func_body.splitlines()
    last_else_ln = 0
    for ln, line in enumerate(lines, 1):
        s = line.strip()
        # 形态有三种（本工程都出现过）：`} else {` / `} else if (...) {` / 独立的 `else`
        if re.match(r"^\}\s*else\s+if\b", s) or re.match(r"^else\s+if\b", s):
            continue
        if re.match(r"^\}\s*else\b", s) or re.match(r"^else\b", s):
            last_else_ln = ln
    if last_else_ln == 0:
        # 没有兜底分支 ⇒ 未知值无处可去，属更严重的问题（暴露为 FAIL）
        return False, 0
    window = "\n".join(lines[last_else_ln - 1: last_else_ln + 30])
    if re.search(r"LOG_ERROR|LOG\(\s*LOG_ERROR", window):
        return True, last_else_ln
    return False, last_else_ln


def check(sources):
    findings = []

    # ---- A: 每个期望 ID 都必须有具名分支，且类型两两不同 ----
    disp = sources.get(DISPATCH_FILE)
    if disp is None:
        findings.append(("FAIL", DISPATCH_FILE, 0, "分发点文件不存在（扫描面塌了）"))
        return findings, 0, 0

    branches = find_branches(disp)
    by_val = {}
    for val, typ, ln in branches:
        by_val.setdefault(val, []).append((typ, ln))

    for want, name in EXPECTED_IDS:
        if want not in by_val:
            findings.append(("FAIL", DISPATCH_FILE, 0,
                             "缺少算法分支 %s(%s)：服务端下发该值时会被静默降级" % (want, name)))

    types_used = []
    for val, lst in by_val.items():
        for typ, ln in lst:
            types_used.append((val, typ, ln))

    # 4 个期望 ID 的类型必须两两不同
    exp_types = []
    for want, name in EXPECTED_IDS:
        if want in by_val:
            exp_types.append(by_val[want][0][0])
    if len(exp_types) == len(set(exp_types)) and len(exp_types) == len(EXPECTED_IDS):
        pass
    elif len(exp_types) > 0:
        findings.append(("FAIL", DISPATCH_FILE, 0,
                         "算法分支复用了同一类型 %s（不同线格式不可共用一个解压器）" % exp_types))

    # ---- B: 兜底不得静默（**只在分发函数体内**判）----
    fn_body, fn_start = extract_function(disp, DISPATCH_FN)
    if fn_body is None:
        findings.append(("FAIL", DISPATCH_FILE, 0,
                         "找不到分发函数 %s ⇒ 扫描面塌了" % DISPATCH_FN))
    else:
        ok_err, rel_ln = has_error_log_in_else(fn_body)
        if not ok_err:
            abs_ln = (fn_start + rel_ln - 1) if rel_ln else fn_start
            findings.append(("FAIL", DISPATCH_FILE, abs_ln,
                             "未知算法的兜底分支没有 ERROR 级日志 ⇒ 静默降级（原缺陷形态）"))

    # ---- C: 引用的类型必须真有定义 ----
    derived = find_derived_types(sources)
    for val, typ, ln in types_used:
        if typ in BASE_ITSELF:
            continue
        if typ not in derived:
            findings.append(("FAIL", DISPATCH_FILE, ln,
                             "分发引用了 %s，但全库找不到 `class %s : public %s` 定义"
                             % (typ, typ, BASE_CLASS)))

    # ---- D: 地板 ----
    n_branch = len(exp_types)
    n_type = len(derived)
    if n_branch < FLOOR_BRANCHES:
        findings.append(("FAIL", DISPATCH_FILE, 0,
                         "具名算法分支只有 %d 条（地板 %d）⇒ 扫描面塌了"
                         % (n_branch, FLOOR_BRANCHES)))
    if n_type < FLOOR_TYPES:
        findings.append(("FAIL", FILE_HINT, 0,
                         "扫描到的 ZlibCompress 派生类只有 %d 个（地板 %d）⇒ 扫描面塌了"
                         % (n_type, FLOOR_TYPES)))

    return findings, n_branch, n_type


# ---- 阳性对照素材 ---------------------------------------------------------

GOOD = """
void onNetworkSetting(Session* s, const std::vector<uint8_t>& p) {
    NetworkSettings ns; ns.Deserializ(p);
    const uint16_t algoId = ns.CompressionAlgorithm;
    std::unique_ptr<ZlibCompress> algo;
    if (algoId == 0) {
        algo = std::make_unique<ZlibCompress>();
    } else if (algoId == 1) {
        algo = std::make_unique<SnappyCompress>();
    } else if (algoId == 2) {
        algo = std::make_unique<ZlibStreamCompressor>();
    } else if (algoId == 0xffff) {
        algo = std::make_unique<NoneCompress>();
    } else {
        LOG(LOG_ERROR, "unknown");
        algo = std::make_unique<ZlibCompress>();
    }
    s->setCompressionAlgorithm(std::move(algo));
}
"""

BAD_MISSING = GOOD.replace(
    """    } else if (algoId == 0xffff) {
        algo = std::make_unique<NoneCompress>();
""", "")

BAD_DUP_TYPE = GOOD.replace("std::make_unique<SnappyCompress>()",
                            "std::make_unique<ZlibCompress>()")

BAD_SILENT = GOOD.replace('        LOG(LOG_ERROR, "unknown");\n', "")


def selftest():
    bad = 0
    total = 0

    def run(label, disp_src, want_fail):
        nonlocal bad, total
        total += 1
        sources = {
            DISPATCH_FILE: disp_src,
            "Crypto/ZlibCompress.h": "class ZlibCompress { };",
            "Crypto/ZlibStreamCompressor.h": "class ZlibStreamCompressor : public ZlibCompress {};",
            "Crypto/PacketCompression.h": (
                "class NoneCompress : public ZlibCompress {};\n"
                "class SnappyCompress : public ZlibCompress {};"),
        }
        findings, nb, nt = check(sources)
        n_fail = len([x for x in findings if x[0] == "FAIL"])
        # 地板检查在单文件对照下会误报，过滤掉 <全库> 的条目
        n_fail_real = len([x for x in findings if x[0] == "FAIL" and x[1] != FILE_HINT])
        ok = (n_fail_real > 0) == want_fail
        print("  %s  %-32s FAIL=%d(want %s)"
              % ("PASS" if ok else "FAIL", label, n_fail_real, ">0" if want_fail else "0"))
        if not ok:
            bad += 1
            for lv, rel, ln, msg in findings:
                if lv == "FAIL" and rel != FILE_HINT:
                    print("        %s:%d %s" % (rel, ln, msg))

    run("四条具名分支（正当实现）", GOOD, False)
    run("缺 0xffff 分支（原缺陷形态）", BAD_MISSING, True)
    run("分支复用同一类型", BAD_DUP_TYPE, True)
    run("兜底无 ERROR 日志（静默降级）", BAD_SILENT, True)

    print("自检：%d/%d 通过" % (total - bad, total))
    return 1 if bad else 0


def report(findings, n_branch, n_type):
    print("=" * 72)
    print("压缩算法分发审计（M6）")
    print("=" * 72)
    print("分发点：%s" % DISPATCH_FILE)
    print("算法分支：%d 条（期望 %d）｜派生类：%d 个（地板 %d）"
          % (n_branch, len(EXPECTED_IDS), n_type, FLOOR_TYPES))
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

    sources = {rel: read(rel) for rel in iter_source_files()}
    findings, nb, nt = check(sources)
    return report(findings, nb, nt)


if __name__ == "__main__":
    sys.exit(main())
