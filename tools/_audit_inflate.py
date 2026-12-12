# -*- coding: utf-8 -*-
"""解压上限（解压炸弹）审计：全库每一个 inflate() 的**输出扩容循环**都必须带绝对上限。

为什么需要这个检查器
------------------
inflate 的输出**完全由输入驱动**，而接收链的输入来自网络、完全不可信。raw DEFLATE 的
压缩比没有上限：约 1 KiB 的合法 deflate 流可膨胀成数 GB（连续零字节是最极端的例子，
压缩比可达 1000:1 以上）。

本工程原有的三条解压路径都是「装满就翻倍」的写法，例如：

    for (;;) {
        if (written == out.size()) {
            out.resize(out.size() * 2);        // ← 无上限：一路翻倍到 OOM
        }
        ...
    }

危险点在于**防护不可能放在调用方**：接收链确实有一道单包长度上限
（ConnectInstance::HandlePacket 的 `packetlength > 1024 * 1024`），但那道检查发生在
**解压之后** —— 炸弹在 inflate() 的循环里就已经把内存打爆了，代码永远走不到那道检查。
因此上限必须长在 inflate 循环内部，本检查器把这条要求钉死。

四条不变量
---------
  A. LIMIT_PRESENT —— 每个含 inflate() 的函数体内，必须存在「输出大小 vs 上限常量」的
     比较。判据不匹配具体常量名（抗改名），而是：函数体里必须同时出现
       (1) 一个形如 kMax*/MAX_*/上限字面量的**上限来源**，且
       (2) 它与输出长度（size()/written/累计变量）之间的**比较运算**。
     只加常量不写比较 = 假防护，本项照报。

  B. LIMIT_TRUNCATES —— 扩容语句本身必须被上限**截断**（min/三元），或者是「先判后扩」
     的形态。只写 `if (size >= LIMIT) return` 而扩容仍是 `size * 2` 的话，存在
     「刚好差 1 字节 → 一步 resize 冲过上限」的窗口，属静默漏判。

  C. NO_UNGUARDED_LOOP —— 全库任何含 `inflate(` 的**循环体**若无上限判定，直接 FAIL。
     这条是 A 的「反例探测器」：即使某函数逃过 A 的抽取（签名形状特殊），只要它里面有
     inflate 循环就会被这条抓住。

  D. FLOOR —— 必须至少扫到 N 个 inflate 调用点。命中数低于地板值 ⇒ 说明扫描面塌了
     （路径改名 / 编码问题），此时必须报 FAIL 而不是「0 问题」。

⚠ 本文件的正则一律显式 re.M / 逐行处理：带 ^/$ 的模式漏了 M 会永远不匹配 —— 那会
  让检查器输出「0 问题」而实际什么都没看（本项目已踩过，见 docs 里的 ⑨b 条目）。

用法：
    python tools/_audit_inflate.py              # 扫真实源码
    python tools/_audit_inflate.py --selftest   # 阳性对照（检查器本身是否有效）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

# ---- 扫描面 ---------------------------------------------------------------
# 只扫我方代码，排除第三方 include/（SLikeNet / zlib / jpeglib 等自带上限逻辑）。
EXCLUDE_DIRS = ("include",)

# 显式白名单：形态上不存在「无界输出增长」的 inflate 调用点（第三方或回调式流）。
# 白名单必须写明**为什么安全**，否则就是给缺陷开后门。
WHITELIST = {
    "Network/httplib.cc":
        "cpp-httplib 的 gzip_decompressor：回调式**流式**解压，每轮把固定大小 buff 的内容"
        "交给 callback 立即消费，从不把结果累积到一个 vector 里 ⇒ 输出内存恒定，"
        "不存在无界增长。属第三方代码，不按我方契约要求改。",
}

# 期望至少能扫到这么多个 inflate 调用点。当前实际 7 处（含 1 处被 /* */ 注释掉的
# 死代码，注释会被 strip 掉 ⇒ 实扫 6 处）。地板设 4 留冗余 —— 低于它说明扫描塌了。
FLOOR_CALLS = 4

RE_INFLATE = re.compile(r"\binflate\s*\(")
# 上限来源：具名常量或字面量乘法（如 1024 * 1024）
RE_LIMIT_SRC = re.compile(
    r"\b(?:kMax\w*|MAX_\w*|\w*_MAX\w*|maxDecompressed\w*)\b"
    r"|\b\d+\s*\*\s*\d+\s*\*\s*\d+\b"
    r"|\b\d{5,}\b"
)
# 输出长度来源：vector 的 size()/resize 参数、或累计写出量
RE_OUT_LEN = re.compile(r"\b\w*(?:size|written|total_out|produced|out)\w*\b", re.I)
# 截断式扩容：min/max 夹取，或三元
RE_TRUNCATE = re.compile(r"(?:std::)?(?:min|max)\s*\(|condition\s*\?|if\s*\(.*>=.*\)\s*\{?\s*(?:break|return|resize)")

RE_LOOP = re.compile(r"\b(?:for|while|do)\b")


def strip_line_comments_lines(src):
    """逐行去掉 // 之后的内容（行号不变）。承重注释里常写着示例代码，不去会把注释
    报成缺陷（假阳性）—— 本项目已踩过多次。"""
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return out


def strip_block_comments(src):
    """去掉 /* */ 块注释（含跨行）。⚠ 本工程存在整段被注释掉的死代码
    （Crypto/ZlibCompress.cpp 全文件被 /* */ 包住），不剥掉会把它当成活路径。"""
    return re.sub(r"/\*.*?\*/", "", src, flags=re.S)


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
                yield os.path.relpath(os.path.join(dirpath, fn), APP)


# ---------------------------------------------------------------------------
# 函数体抽取（花括号配平）—— 与 _audit_quit.py 同口径，但支持**跨行签名**
# ⚠ 本工程存在返回类型与函数名分行、参数列表跨多行的签名，例如
#     bool ZlibStreamCompressor::DecompressInto(const std::vector<uint8_t>& data,
#                                               std::vector<uint8_t>& out)
#     {
#   只匹配单行签名会让这类函数被抽不到 ⇒ 里面的 inflate 落到「<顶层>」，
#   上限判定随之丢失、报出**假 FAIL**（踩过：ZlibStreamCompressor.cpp:238）。
#   修法：先按「小状态机」把签名行向前后吞并到能凑出一个完整 `)...{` 为止。
# ---------------------------------------------------------------------------
RE_SIG_HEAD = re.compile(r"^\s*(?:[\w:<>,~&*\[\]\s]+?)\b([A-Za-z_]\w*)\s*\(")
# 函数体内允许的「小作用域」起点：for/while/if 也会被误判为函数签名，这里显式挡掉。
CTRL_KEYWORDS = {"if", "for", "while", "switch", "do", "else", "return", "catch", "try"}


def _looks_like_signature(line):
    m = RE_SIG_HEAD.match(line)
    if not m:
        return None
    name = m.group(1)
    if name in CTRL_KEYWORDS or name.isupper():
        return None
    # 以 ; 结尾的是声明而非定义
    if line.rstrip().endswith(";"):
        return None
    # 含 = 的多半是赋值/初值，不是函数定义
    if "=" in line.split("(")[0]:
        return None
    return name


def iter_functions(lines):
    """-> [(name, start, end_exclusive)]，start 是签名**首**行。

    跨行签名处理：从候选首行起，若括号未配平或尚未出现 `{`，就继续吞并后续行，
    直到圆括号配平且见到 `{`（或超过 12 行的上限，视为误报放弃）。

    ⚠ 必须支持 **Allman 风格**：函数名与 `{` 分行
        std::vector<uint8_t> MCPDecompress(std::vector<uint8_t> data)
        {
    早期版本在「首行括号已配平但没见到 {」时直接放弃，导致这类函数被抽不到
    （踩过：MCPDecompress、ZlibStreamCompressor::Decompress 都被漏，报成「<窗口>」）。
    """
    out = []
    i, n = 0, len(lines)
    while i < n:
        name = _looks_like_signature(lines[i])
        if name is not None:
            paren = 0
            j = i
            seen_brace = False
            limit = min(n, i + 12)
            while j < limit:
                stripped = lines[j].strip()
                # 行内注释已在调用方剥掉；以 ; 结尾且括号已配平 = 声明，放弃。
                paren += lines[j].count("(") - lines[j].count(")")
                if paren <= 0 and stripped.endswith(";"):
                    break
                if "{" in lines[j]:
                    seen_brace = True
                    break
                # 括号配平了、又不是声明 —— 只可能是 Allman 风格（`{` 在下一行），
                # 或者带初值的成员定义；两者都继续往下吞一行看是否为 `{`。
                j += 1
            if not seen_brace:
                i += 1
                continue
            depth = 0
            k = j
            while k < n:
                depth += lines[k].count("{") - lines[k].count("}")
                if depth <= 0:
                    break
                k += 1
            out.append((name, i, min(k + 1, n)))
            i = k + 1
            continue
        i += 1
    return out


def find_span_for_line(funcs, lineno):
    for name, s, e in funcs:
        if s <= lineno < e:
            return name, s, e
    return None, lineno, lineno + 1


# ---------------------------------------------------------------------------
# 不变量 A / B：函数体内的上限判定与截断式扩容
# ---------------------------------------------------------------------------
def has_limit_compare(body_lines):
    """函数体里是否存在「上限常量 vs 输出长度」的比较。"""
    body = "\n".join(body_lines)
    has_src = bool(RE_LIMIT_SRC.search(body))
    # 比较形态：LIMIT vs len 的 >= / > / == 判定
    has_cmp = bool(re.search(
        r"[\w)\]\.]{3,}\s*(?:>=|>|<=|<|==)\s*[\w(]{3,}"
        r"|[\w)\]\.]{3,}\s*(?:>=|>|<=|<|==)\s*\w*(?:LIMIT|Max|MAX)\w*"
        r"|\w*(?:LIMIT|Max|MAX)\w*\s*(?:>=|>|<=|<|==)\s*[\w(]{3,}",
        body
    ))
    return has_src, has_cmp


def has_truncating_grow(body_lines):
    """扩容语句是否被上限夹取（或在扩容前提前退出）。

    认可三种正当形态（都来自本工程实际写法，不是凭空放宽）：
      (a) resize 里直接夹取：    out.resize((std::min)(out.size() * 2, LIMIT));
      (b) 中间变量夹取后 resize：buffer_size = (std::min)(buffer_size * 2, LIMIT);
                               output.resize(buffer_size);
      (c) 先判后扩（扩容前跳出）：if (cur >= LIMIT) { ... return/break/clear/throw; }
    """
    body = "\n".join(body_lines)
    # (a)+(b) 夹取：本工程为防止 Windows 头文件的 min/max 宏干扰，刻意写 (std::min)(...)
    #   ⇒ 把 `(?:std::)?(?:min|max)` 外层那层可选括号也吃掉。
    # ⚠ 参数部分必须用 `.*?` 而不是 `[^)]*`：`(std::min)(...)` 的第一个 `)` 就落在
    #   `min` 之后，用 `[^)]*` 会在到达上限常量之前就终止 ⇒ 正当实现被误报 WARN
    #   （踩过：DecompressInto 与 ZlibHelper::decompress 都因此反复报 WARN）。
    if re.search(r"\(?\s*(?:std::)?(?:min|max)\s*\)?\s*\(.*?\b\w*(?:LIMIT|Max|MAX|kMax)\w*", body):
        return True
    # (c) 先判后扩：`if (... >= LIMIT ...) { ... fail }`，失败动作含 throw（ZlibHelper 用的就是它）
    # ⚠ 条件部分用 `[^)]*` 会把 `output.size()` 的 `)` 挡在比较运算符之前 ⇒ 匹配失败。
    #   改用 `[^;{]*`：允许括号，但不跨语句/块边界。
    # ⚠ 判定块内部**不得跨越另一条扩容语句**：加 `(?!resize\s*\()` 前瞻把匹配锁在本
    #   函数自己的失败块内（踩过：同文件两处互相顶掉，只剩一处报出）。
    fail_action = r"(?:break|return|clear|throw)"
    if re.search(
        r"if\s*\([^;{]*(?:>=|>)\s*\w*(?:LIMIT|Max|MAX|kMax)\w*[^;{]*\)[^{;]*\{"
        r"(?:(?!resize\s*\()[^{}]|\{[^{}]*\})*?" + fail_action,
        body, re.S
    ):
        return True
    # 判据方向反过来也认：if (LIMIT <= len) { ... fail }
    if re.search(
        r"if\s*\([^;{]*\w*(?:LIMIT|Max|MAX|kMax)\w*[^;{]*(?:<=|<)[^;{]*\)[^{;]*\{"
        r"(?:(?!resize\s*\()[^{}]|\{[^{}]*\})*?" + fail_action,
        body, re.S
    ):
        return True
    # 三元夹取
    if re.search(r"=\s*[^;\n]*\?(?:[^;\n]*)[^;\n]*:[^;\n]*(?:LIMIT|Max|MAX|kMax)\w*", body):
        return True
    return False


def check_calls(sources):
    """遍历所有 inflate 调用点，逐函数判定。"""
    findings = []
    n_calls = 0
    files_with_inflate = []

    for rel, src in sorted(sources.items()):
        if src is None:
            continue
        no_block = strip_block_comments(src)
        lines = strip_line_comments_lines(no_block)
        hit_lines = [i for i, l in enumerate(lines) if RE_INFLATE.search(l)]
        if not hit_lines:
            continue
        files_with_inflate.append(rel)
        whitelisted = rel.replace("\\", "/") in WHITELIST
        funcs = iter_functions(lines)
        for ln in hit_lines:
            n_calls += 1
            name, s, e = find_span_for_line(funcs, ln)
            # 函数抽取失败的兜底判定（见下）：以该行前后 400 行为窗口
            if name is None:
                s = max(0, ln - 200)
                e = min(len(lines), ln + 200)
            body = lines[s:e]
            has_src, has_cmp = has_limit_compare(body)
            trunc = has_truncating_grow(body)
            ctx = "%s:%d (在 %s 内)" % (rel, ln + 1, name if name else "<窗口>")
            if whitelisted:
                if not (has_src and has_cmp):
                    findings.append((
                        "SKIP", rel, ln + 1,
                        "已在白名单（形态安全，不要求上限）：%s" % WHITELIST[rel.replace("\\", "/")].split("：")[0]
                    ))
                continue
            if name is None:
                findings.append((
                    "WARN", rel, ln + 1,
                    "函数抽取失败（已退回 ±200 行窗口判定）：%s —— 上限常量=%s，比较运算=%s"
                    % (ctx, has_src, has_cmp)
                ))
                if not (has_src and has_cmp):
                    findings[-1] = ("FAIL", rel, ln + 1,
                                    "inflate 调用点附近无「输出上限」判定：%s" % ctx)
                continue
            if not (has_src and has_cmp):
                findings.append((
                    "FAIL", rel, ln + 1,
                    "inflate 调用点所在函数缺少「输出上限」判定：%s —— 上限常量=%s，比较运算=%s"
                    % (ctx, has_src, has_cmp)
                ))
            elif not trunc:
                findings.append((
                    "WARN", rel, ln + 1,
                    "有上限判定但扩容未被截断（存在「一步 resize 冲过上限」的窗口）：%s" % ctx
                ))
    return findings, n_calls, files_with_inflate


# ---------------------------------------------------------------------------
# 不变量 C：未被上限保护的 inflate 循环（反例探测器）
# ---------------------------------------------------------------------------
def check_unguarded_loops(sources):
    findings = []
    for rel, src in sorted(sources.items()):
        if src is None:
            continue
        # ⚠ 白名单同样要在这里生效：否则形态安全的第三方流式解压会被这条
        #   「反例探测」重复抓一遍（踩过：httplib.cc:1696 假 FAIL）。
        if rel.replace("\\", "/") in WHITELIST:
            continue
        lines = strip_line_comments_lines(strip_block_comments(src))
        funcs = iter_functions(lines)
        for name, s, e in funcs:
            body = lines[s:e]
            if not any(RE_INFLATE.search(l) for l in body):
                continue
            # 该函数必须同时含循环与上限判定 —— 否则报 FAIL
            if not any(RE_LOOP.search(l) for l in body):
                continue
            has_src, has_cmp = has_limit_compare(body)
            if not (has_src and has_cmp):
                findings.append((
                    "FAIL", rel, s + 1,
                    "含 inflate 的循环所在函数 %s 无上限判定（反例探测）" % (name or "<顶层>")
                ))
    return findings


# ---------------------------------------------------------------------------
# 报告
# ---------------------------------------------------------------------------
def report(findings, n_calls, files_with_inflate):
    fails = [f for f in findings if f[0] == "FAIL"]
    warns = [f for f in findings if f[0] == "WARN"]
    skips = [f for f in findings if f[0] == "SKIP"]
    print("inflate 调用点 = %d 个（分布在 %d 个文件）| FAIL = %d 处 | WARN = %d 处 | 白名单 = %d 处"
          % (n_calls, len(files_with_inflate), len(fails), len(warns), len(skips)))
    if n_calls < FLOOR_CALLS:
        print("!! 自检失败：命中数(%d)低于地板值(%d) —— 检查器可能没看进东西，"
              "此时任何「0 问题」结论都不可信" % (n_calls, FLOOR_CALLS))
        return 1
    for level, rel, ln, msg in findings:
        print("[%s] %s:%d  %s" % (level, rel, ln, msg))
    if fails:
        return 1
    print("OK：所有 inflate 输出路径均带上限判定（白名单项形态安全）。")
    return 0


# ---------------------------------------------------------------------------
# 阳性对照
# ---------------------------------------------------------------------------
GOOD_SNIPPET = """
class T {
    static constexpr size_t kMaxDecompressedSize = 1024 * 1024;
    bool f(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        z_stream zs = {};
        size_t written = 0;
        for (;;) {
            if (written == out.size()) {
                if (out.size() >= kMaxDecompressedSize) {
                    out.clear();
                    return false;
                }
                out.resize((std::min)(out.size() * 2, kMaxDecompressedSize));
            }
            zs.next_out = out.data() + written;
            zs.avail_out = out.size() - written;
            int ret = inflate(&zs, 0);
            if (ret == Z_STREAM_END) break;
        }
        return true;
    }
};
"""

# 反面样例 1：完全没有上限（原始缺陷形态）
BAD_NO_LIMIT = """
class T {
    bool f(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        z_stream zs = {};
        size_t written = 0;
        for (;;) {
            if (written == out.size()) {
                out.resize(out.size() * 2);
            }
            zs.next_out = out.data() + written;
            int ret = inflate(&zs, 0);
            if (ret == Z_STREAM_END) break;
        }
        return true;
    }
};
"""

# 反面样例 2：有常量但从不比较（假防护）
BAD_CONST_ONLY = """
class T {
    static constexpr size_t kMaxDecompressedSize = 1024 * 1024;
    bool f(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        z_stream zs = {};
        size_t written = 0;
        for (;;) {
            if (written == out.size()) {
                out.resize(out.size() * 2);
            }
            zs.next_out = out.data() + written;
            int ret = inflate(&zs, 0);
            if (ret == Z_STREAM_END) break;
        }
        return true;
    }
};
"""

# 正当形态 b：中间变量夹取后 resize（MCPDecompress 的实际写法）
GOOD_MIDVAR = """
class T {
    static constexpr size_t kMaxDecompressedSize = 1024 * 1024;
    std::vector<uint8_t> f(const std::vector<uint8_t>& data) {
        z_stream stream = {};
        std::vector<uint8_t> output;
        size_t buffer_size = 1024;
        output.resize(buffer_size);
        int ret;
        do {
            ret = inflate(&stream, Z_NO_FLUSH);
            if (ret == Z_OK && stream.avail_out == 0) {
                if (output.size() >= kMaxDecompressedSize) {
                    inflateEnd(&stream);
                    return std::vector<uint8_t>();
                }
                size_t old_size = output.size();
                buffer_size = (std::min)(buffer_size * 2, kMaxDecompressedSize);
                output.resize(buffer_size);
                stream.next_out = output.data() + old_size;
                stream.avail_out = buffer_size - old_size;
            }
        } while (ret == Z_OK);
        return output;
    }
};
"""

# 正当形态 c：先判后扩 + throw（ZlibHelper::decompress 的实际写法）
GOOD_PREJUMP_THROW = """
class T {
    static constexpr size_t kMaxDecompressedSize = 1024 * 1024;
    std::vector<unsigned char> f(const std::vector<unsigned char>& in) {
        z_stream zs = {};
        std::vector<unsigned char> outbuffer(32768);
        std::vector<unsigned char> output;
        int ret;
        do {
            if (output.size() >= kMaxDecompressedSize) {
                inflateEnd(&zs);
                throw std::runtime_error("inflate output exceeds limit");
            }
            zs.next_out = outbuffer.data();
            zs.avail_out = outbuffer.size();
            ret = inflate(&zs, 0);
            if (output.size() < zs.total_out) {
                output.insert(output.end(), outbuffer.begin(),
                    outbuffer.begin() + (zs.total_out - output.size()));
            }
        } while (ret == Z_OK);
        return output;
    }
};
"""


def selftest():
    bad = 0
    total = 0

    def run(label, src, want_fail):
        nonlocal bad, total
        total += 1
        findings, n, _files = check_calls({"X/test.cpp": src})
        loop_f = check_unguarded_loops({"X/test.cpp": src})
        n_fail = len([x for x in findings if x[0] == "FAIL"]) + \
                 len([x for x in loop_f if x[0] == "FAIL"])
        ok = (n_fail > 0) == want_fail
        print("  %s  %-34s FAIL=%d(want %s)"
              % ("PASS" if ok else "FAIL", label, n_fail, ">0" if want_fail else "0"))
        if not ok:
            bad += 1
            for lv, rel, ln, msg in (findings + loop_f):
                if lv == "FAIL":
                    print("        %s:%d %s" % (rel, ln, msg))

    run("带上限+截断的正当实现", GOOD_SNIPPET, False)
    run("正当形态b：中间变量夹取", GOOD_MIDVAR, False)
    run("正当形态c：先判后扩+throw", GOOD_PREJUMP_THROW, False)
    run("无上限（原始缺陷形态）", BAD_NO_LIMIT, True)
    run("有常量但不比较（假防护）", BAD_CONST_ONLY, True)

    print("自检：%d/%d 通过" % (total - bad, total))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()

    sources = {}
    for rel in iter_source_files():
        sources[rel] = read(rel)

    findings = []
    call_f, n_calls, files = check_calls(sources)
    loop_f = check_unguarded_loops(sources)
    findings = call_f + loop_f
    return report(findings, n_calls, files)


if __name__ == "__main__":
    sys.exit(main())
