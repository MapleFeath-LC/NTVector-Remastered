# -*- coding: utf-8 -*-
"""持久流 / 逐消息解压流的**契约归属**审计（M7 的守门器）。

为什么需要这个检查器
------------------
本工程有**两套线格式**共用基类 `ZlibCompress`，靠 CompressionAlgorithm 分发：

    0       Flate   -> ZlibCompress          每条消息**独立** raw deflate 流
    1       Snappy  -> SnappyCompress         裸 block
    2       NetEase -> ZlibStreamCompressor   跨消息**持久** deflate 流
    0xffff  None    -> NoneCompress           明文

两者最要命的区别是 **z_stream 要不要在消息之间 reset**：

  * 逐消息（ID 0）：必须每条消息 `inflateReset`/`deflateReset`，否则第 2 条起
    inflate 会停在 DONE/FINISH 状态、不消费输入 ⇒ 之后所有包被静默丢弃。
  * 持久流（ID 2）：**绝不能** reset —— 跨消息的**后向引用**（第 N 条引用第 N-1
    条的历史）正是这套线格式的契约本身。一旦误加 reset，短消息仍能各自解出，
    但任何真正跨消息引用的包会花式失败 —— 且**不报错**（因为解出来的字节看着像
    合法前缀），是典型的「静默失效」。

这个「要不要 reset」的分野无法用单元测试保证长期不漂移：未来有人「顺手统一」
给两个类都加上 reset（或都删掉），单看某一条短消息的往返测试**照样通过**。
因此用静态判据把它钉死。

外部契约（三份实现交叉验证）
--------------------------
  flowers-for-machines / NexusEgo 的
  core/minecraft/protocol/packet/compression.go：
    * NetEase 压缩用 `w.Flush()`（不 Close）⇒ 流**无结束标记**；
    * NetEase 解压每次 `Reset(buf, n.dict)`，dict = 上一条解出的**尾部 32 KiB**；
    * 即「跨消息引用」是契约，不是优化。

四条不变量
---------
  A. PERSISTENT_NO_RESET —— 派生自 ZlibCompress 的**持久流**类
     （识别判据：类体内出现 `Z_SYNC_FLUSH` 收尾，或类名含 Stream），其压缩/解压
     路径内**不得**出现 `(deflate|inflate)Reset(`。出现即 FAIL。

  B. PERMSG_MUST_RESET —— 基类 `ZlibCompress::CompressInto` / `DecompressInto`
     必须**各自**出现 `deflateReset(` / `inflateReset(`。缺失即 FAIL（这是 ID 0
     的既有硬契约，也是两类实现的分野基线）。

  C. RAW_WINDOWBITS —— 全库 `(deflate|inflate)Init2(` 的 windowBits 实参必须是
     `-15` / `-MAX_WBITS`（raw DEFLATE，无 zlib 头尾）。出现正数（会带 2 字节
     zlib 头）即 FAIL —— 那会与 MC 协议不符、每个包错位 2 字节。

  D. FLOOR —— 必须至少扫到 N 个压缩相关符号（init/reset/类定义）。命中数低于地板
     值 ⇒ 扫描面塌了，报 FAIL 而不是「0 问题」。

⚠ 本文件的正则一律显式 re.M / 逐行处理；带 ^/$ 的模式漏了 M 会永远不匹配，
  那会让检查器输出「0 问题」而实际什么都没看（本项目已踩过，见 ⑨b）。
⚠ 承重注释里常写着示例代码（本工程的注释尤其多），必须先剥 `//` 行注释与
  `/* */` 块注释再判，否则把注释里的 `inflateReset` 报成缺陷。

用法：
    python tools/_audit_stream.py              # 扫真实源码
    python tools/_audit_stream.py --selftest   # 阳性对照（检查器本身是否有效）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

# 只扫我方代码，排除第三方 include/。
EXCLUDE_DIRS = ("include",)

# 期待至少扫到这么多个压缩符号（init/reset/窗口位/类定义）。
FLOOR_SYMBOLS = 8

RE_INIT2 = re.compile(r"\b(deflate|inflate)Init2\s*\(([^;]*?)\)\s*(?:;|!=|==)")
RE_DEFLATE_RESET = re.compile(r"\bdeflateReset\s*\(")
RE_INFLATE_RESET = re.compile(r"\binflateReset\s*\(")
RE_SYNC_FLUSH = re.compile(r"\bZ_SYNC_FLUSH\b")
RE_FINISH = re.compile(r"\bZ_FINISH\b")
# ⚠ 支持 **Allman 风格**（`class X` 与 `{` 分行，本工程 ZlibCompress.h 就是）：
#   只匹配同行 `{` 会把基类整个漏掉 ⇒ 抽不到类体 ⇒ 假 FAIL（本检查器初版即踩）。
RE_CLASS_STREAM = re.compile(r"^\s*class\s+(\w+)\s*(?::[^{]*?)?\s*\{?\s*$")

# 第三方白名单：形态正当但不适用我方契约（必须写明为什么安全，否则就是开后门）。
WHITELIST_INIT2 = {
    "Network/httplib.cc":
        "cpp-httplib 的 gzip 解压用 zlib 封装（windowBits = 32 + 15 = 自动识别 gzip/zlib 头），"
        "这是 HTTP 响应的标准形态，与本工程 MC 协议的 raw deflate 无关；属第三方，不改。",
}


def strip_line_comments(src):
    """逐行去掉 // 之后的内容（行号不变）。承重注释里常写示例代码，不去会误报。"""
    return "\n".join(line.split("//", 1)[0] for line in src.splitlines())


def strip_block_comments(src):
    """去掉 /* */ 块注释（含跨行）。⚠ 本工程存在整文件被 /* */ 包住的死代码
    （Crypto/ZlibCompress.cpp 顶部就是），不剥会把死代码当活路径。"""
    return re.sub(r"/\*.*?\*/", "", src, flags=re.S)


def clean(src):
    return strip_line_comments(strip_block_comments(src))


def read(rel):
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8",
                       errors="replace").read()
    except OSError:
        return None


def relpath_of(rel):
    return rel


def brace_body(lines, start):
    """从 start 行（含 `{` 的那一行或其后第一行）起，按花括号配平取体。"""
    depth = 0
    started = False
    out = []
    for k in range(start, len(lines)):
        ln = lines[k]
        out.append(ln)
        for ch in ln:
            if ch == "{":
                depth += 1
                started = True
            elif ch == "}":
                depth -= 1
        if started and depth <= 0:
            break
    return out


def find_class_body(src_lines, idx):
    """idx 行的 `class X [{]` 起取类体（含嵌套）。支持 Allman 风格：`{` 可能在下一行。
    返回 (name, body_lines, end_idx)。"""
    m = RE_CLASS_STREAM.search(src_lines[idx])
    name = m.group(1) if m else "<anon>"
    # 找含 `{` 的那一行：同行没有就往下找（最多 3 行，够 Allman 用）。
    brace_line = idx
    for k in range(idx, min(idx + 3, len(src_lines))):
        if "{" in src_lines[k]:
            brace_line = k
            break
    body = brace_body(src_lines, brace_line)
    return name, body, brace_line + len(body)


def iter_source_files():
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if fn.lower().endswith((".cpp", ".h", ".hpp", ".cc")):
                yield os.path.relpath(os.path.join(dirpath, fn), APP)


# ---------------------------------------------------------------------------
# 抽取：把编译单元拆成「顶层区 + 每个类的体」——这样 A 项的判据（某类里有没有
# reset）才能按类归属，而不是全文件一刀切。
# ---------------------------------------------------------------------------
def split_scopes(rel, raw):
    """-> (top_lines, [(class_name, class_lines, is_stream_derived), ...])"""
    src = clean(raw)
    lines = src.split("\n")
    classes = []
    top = []
    i = 0
    while i < len(lines):
        m = RE_CLASS_STREAM.search(lines[i])
        if m:
            name, body, end = find_class_body(lines, i)
            head = lines[i]
            # 是否派生自 ZlibCompress / 名字含 Stream？持久流识别用两条判据。
            is_derived = ("ZlibCompress" in head) or ("Stream" in name)
            classes.append((name, body, is_derived))
            i = end
        else:
            top.append(lines[i])
            i += 1
    return top, classes


def check_persistent_no_reset(rel, top, classes):
    """A：持久流类内不得出现 Reset。"""
    findings = []
    for name, body, is_stream in classes:
        if not is_stream:
            continue
        text = "\n".join(body)
        # 用 Z_SYNC_FLUSH 收尾 = 持久流的操作特征；类名含 Stream 也算。
        persistent = (RE_SYNC_FLUSH.search(text) is not None) or ("Stream" in name)
        if not persistent:
            continue
        for ln, line in enumerate(body, 1):
            if RE_DEFLATE_RESET.search(line) or RE_INFLATE_RESET.search(line):
                findings.append(("FAIL", rel, ln,
                                 "持久流类 %s 内出现 Reset（破坏跨消息后向引用）: %s"
                                 % (name, line.strip())))
    return findings, len(classes)


def check_permsg_reset(rel, top, classes):
    """B：基类 ZlibCompress 的 CompressInto/DecompressInto 必须各自 reset。

    ⚠ 只对**真正定义**该类的文件判 —— 工程根有转发 shim（`application/ZlibCompress.h`
      只有一行 `#include "Crypto/ZlibCompress.h"`），它不含类体，对它判会得到
      「缺 reset」的**假 FAIL**（本检查器初版即踩）。判据：该文件里必须真的抽到了
      `class ZlibCompress` 定义才继续。
    """
    findings = []
    body = None
    for name, cls_body, _is in classes:
        if name == "ZlibCompress":
            body = cls_body
            break
    if body is None:
        return findings          # 该文件不是基类的定义处（可能是 shim）⇒ 不判
    joined = "\n".join(body)
    if not RE_DEFLATE_RESET.search(joined):
        findings.append(("FAIL", rel, 1,
                         "基类 ZlibCompress 缺 deflateReset（逐消息流必须每条 reset）"))
    if not RE_INFLATE_RESET.search(joined):
        findings.append(("FAIL", rel, 1,
                         "基类 ZlibCompress 缺 inflateReset（逐消息流必须每条 reset）"))
    return findings


def check_windowbits(sources):
    """C：所有 Init2 的 windowBits 必须为负（raw）。"""
    findings = []
    n = 0
    for rel, raw in sources.items():
        if raw is None:
            continue
        src = clean(raw)
        for m in RE_INIT2.finditer(src):
            n += 1
            args = m.group(2)
            ln = src[:m.start()].count("\n") + 1
            # 白名单：第三方正当形态。
            if any(rel.replace("\\", "/").endswith(k) for k in WHITELIST_INIT2):
                continue
            # windowBits 是 Init2 的倒数第 2 个实参（strategy 是最后一个）。
            parts = re.split(r",", args)
            wb = None
            for p in parts:
                p = p.strip()
                if p in ("-15", "-MAX_WBITS"):
                    wb = p
            if wb is None:
                # 若整串里出现裸正数 15（或 MAX_WBITS 不带负号）⇒ 报错。
                if re.search(r"(?<!-)\b15\b", args) or re.search(r"(?<!-)\bMAX_WBITS\b", args):
                    findings.append(("FAIL", rel, ln,
                                     "Init2 的 windowBits 非负（会带 zlib 头）: %s"
                                     % args.strip()))
    return findings, n


def scan(sources):
    findings = []
    n_sym = 0
    n_classes = 0
    for rel, raw in sorted(sources.items()):
        if raw is None:
            continue
        src = clean(raw)
        n_sym += len(RE_DEFLATE_RESET.findall(src))
        n_sym += len(RE_INFLATE_RESET.findall(src))
        n_sym += len(RE_INIT2.findall(src))
        top, classes = split_scopes(rel, raw)
        n_classes += len(classes)
        f, nc = check_persistent_no_reset(rel, top, classes)
        findings += f
        findings += check_permsg_reset(rel, top, classes)
    f, n_init = check_windowbits(sources)
    findings += f
    n_sym += n_classes
    return findings, n_sym, n_classes


def report(findings, n_sym, n_classes):
    fails = [f for f in findings if f[0] == "FAIL"]
    print("扫描符号数=%d（含类定义 %d），FAIL=%d" % (n_sym, n_classes, len(fails)))
    if n_sym < FLOOR_SYMBOLS:
        print("FAIL  地板未达：只扫到 %d 个符号（期望 >= %d）⇒ 扫描面可能塌了"
              % (n_sym, FLOOR_SYMBOLS))
        return 1
    for lv, rel, ln, msg in fails:
        print("%s  %s:%d  %s" % (lv, rel, ln, msg))
    if not fails:
        print("OK：持久流/逐消息的 reset 归属、windowBits 契约均成立")
        return 0
    return 1


# ---------------------------------------------------------------------------
# 自检：每个正当形态必须 0 FAIL；每个缺陷形态必须 >0 FAIL。
# ---------------------------------------------------------------------------
GOOD_PERSISTENT = """
class ZlibStreamCompressor : public ZlibCompress {
public:
    bool DecompressInto(const std::vector<uint8_t>& d, std::vector<uint8_t>& o) {
        zs_d.next_in = d.data(); zs_d.avail_in = d.size();
        int code = inflate(&zs_d, Z_NO_FLUSH);
        code = deflate(&zs_c, Z_SYNC_FLUSH);
        return true;
    }
    void initDecompressor() { inflateInit2(&zs_d, -15); }
    void initCompressor(int level) {
        deflateInit2(&zs_c, level, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    }
};
"""

BAD_PERSISTENT_RESET = """
class ZlibStreamCompressor : public ZlibCompress {
public:
    bool DecompressInto(const std::vector<uint8_t>& d, std::vector<uint8_t>& o) {
        code = deflate(&zs_c, Z_SYNC_FLUSH);
        inflateReset(&zs_d);
        return true;
    }
    void initDecompressor() { inflateInit2(&zs_d, -15); }
};
"""

GOOD_PERMSG = """
class ZlibCompress {
public:
    bool CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        deflateReset(m_cstream);
        const int ret = deflate(m_cstream, Z_FINISH);
        return ret == Z_STREAM_END;
    }
    bool DecompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        inflateReset(m_dstream);
        return true;
    }
    bool ensureCompressor() { deflateInit2(m_cstream, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY); }
    bool ensureDecompressor() { inflateInit2(m_dstream, -15); }
};
"""

BAD_PERMSG_NO_RESET = """
class ZlibCompress {
public:
    bool CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        const int ret = deflate(m_cstream, Z_FINISH);
        return ret == Z_STREAM_END;
    }
    bool DecompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out) {
        return true;
    }
};
"""

BAD_WINDOWBITS = """
class ZlibCompress {
public:
    bool ensureCompressor() { deflateInit2(m_cstream, 6, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY); }
};
"""

BAD_COMMENT_ONLY = """
class ZlibStreamCompressor : public ZlibCompress {
public:
    bool DecompressInto(const std::vector<uint8_t>& d, std::vector<uint8_t>& o) {
        // inflateReset(&zs_d);   // 承重注释：说明为什么不能 reset
        code = deflate(&zs_c, Z_SYNC_FLUSH);
        return true;
    }
};
"""

# 根转发 shim：只有 #include，没有类体。对它判「缺 reset」是假 FAIL。
GOOD_SHIM = """#pragma once
#include "Crypto/ZlibCompress.h"
"""

# Allman 风格的基类定义（`{` 分行）—— 用来钉死类抽取器的分行修复。
GOOD_PERMSG_ALLMAN = """
class ZlibCompress
{
public:
    bool CompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out)
    {
        deflateReset(m_cstream);
        return true;
    }
    bool DecompressInto(const std::vector<uint8_t>& data, std::vector<uint8_t>& out)
    {
        inflateReset(m_dstream);
        return true;
    }
};
"""


def selftest():
    bad = 0
    total = 0

    def run(label, src, want_fail, files=None):
        nonlocal bad, total
        total += 1
        files = files or {"X/ZlibStreamCompressor.h": src}
        findings, n_sym, n_cls = scan(files)
        n_fail = len([f for f in findings if f[0] == "FAIL"])
        ok = (n_fail > 0) == want_fail
        print("  %s  %-40s FAIL=%d(want %s)"
              % ("PASS" if ok else "FAIL", label, n_fail, ">0" if want_fail else "0"))
        if not ok:
            bad += 1
            for lv, rel, ln, msg in findings:
                if lv == "FAIL":
                    print("        %s:%d %s" % (rel, ln, msg))

    run("正当：持久流无 reset + raw windowBits", GOOD_PERSISTENT, False)
    run("缺陷：持久流里加了 reset", BAD_PERSISTENT_RESET, True)
    run("正当：逐消息流带 reset", GOOD_PERMSG, False,
        {"X/ZlibCompress.h": GOOD_PERMSG})
    run("缺陷：逐消息流缺 reset", BAD_PERMSG_NO_RESET, True,
        {"X/ZlibCompress.h": BAD_PERMSG_NO_RESET})
    run("缺陷：windowBits 为正（带 zlib 头）", BAD_WINDOWBITS, True,
        {"X/ZlibCompress.h": BAD_WINDOWBITS})
    run("检查器健壮性：注释里的 reset 不算数", BAD_COMMENT_ONLY, False)
    run("检查器健壮性：根 shim（仅 #include）不判缺 reset", GOOD_SHIM, False,
        {"ZlibCompress.h": GOOD_SHIM})
    run("正当：Allman 风格基类定义（{ 分行）", GOOD_PERMSG_ALLMAN, False,
        {"Crypto/ZlibCompress.h": GOOD_PERMSG_ALLMAN})

    print("自检：%d/%d 通过" % (total - bad, total))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()

    sources = {}
    for rel in iter_source_files():
        sources[rel] = read(rel)

    findings, n_sym, n_cls = scan(sources)
    return report(findings, n_sym, n_cls)


if __name__ == "__main__":
    sys.exit(main())
