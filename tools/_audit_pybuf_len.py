#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""守门器 15 号：PyArg_ParseTuple 的 `y#`/`s#` 长度参数必须被消费。

契约（本轮由「nethard-core / g79client 交叉验证」派生，见
docs/第65轮全库复核报告.md §3）：
    `y#` / `s#` / `z#` 这类「buffer + 长度」格式串，**取到的 length 必须真实参与构造**，
    不得被写死常量替代。写死常量的后果是双向的：
      - 实参比常量短  -> 越界读取（UB）
      - 实参比常量长  -> 静默截断（签名/摘要算错）

不变量：
  A. LENGTH_CONSUMED —— 每个 `y#`/`s#`/`z#` 的 length 形参，必须在同函数体内
     出现在「非取地址」的表达式里（即被真正使用），否则 FAIL。
  B. NO_HARDCODED_BUF_CTOR —— 不得出现 `std::string(<buf>, <整数常量>)` 形态，
     其中 <buf> 是同一个格式串里 `y#`/`s#` 取到的缓冲指针。这类写法就是「弃 length 用常量」。
  C. WRONG_LEN_TYPE —— `PY_SSIZE_T_CLEAN` 下 length 形参必须声明为 `Py_ssize_t`
     （int 在 64 位上会把高 32 位吃掉，长度 >2GB 时截断；更常见的是与 `y#` 的
     写入宽度不匹配）。声明成 `int`/`unsigned` 的判 WARN。
  D. FLOOR —— 扫描面塌陷保护：必须真的扫到若干 `y#`/`s#` 格式串，否则 FAIL
     （防止正则写错导致「0 问题」假通过）。

用法：
    python tools/_audit_pybuf_len.py            # 扫描 application/ 下全部 .cpp/.h
    python tools/_audit_pybuf_len.py --selftest # 只跑内建用例

自检要求：撤掉任一不变量支持，必须至少有一个用例转 FAIL。
"""

import argparse
import os
import re
import sys

# ---------------------------------------------------------------- 常量与正则

APP_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "application")

# 带长度消费的格式串单元：# 结尾的 s/y/z/et/es（本项目主要用 s#/y#）
RE_HASH_FMT = re.compile(r"[yzs]#")

# PyArg_ParseTuple(...) 整条语句（跨行）
RE_PARSETUPLE = re.compile(r"PyArg_ParseTuple\s*\(", re.M)

# std::string(<ident>, <整数字面量>) —— 疑似「弃 length 用常量」
RE_HARDCODED_CTOR = re.compile(
    r"std::string\s*\(\s*([A-Za-z_]\w*)\s*,\s*(\d+)\s*\)"
)


# ---------------------------------------------------------------- 工具函数

def read_text(path):
    """宽容解码：源码可能含 GBK 注释。"""
    with open(path, "rb") as f:
        raw = f.read()
    for enc in ("utf-8", "utf-8-sig", "gbk", "latin-1"):
        try:
            return raw.decode(enc)
        except (UnicodeDecodeError, LookupError):
            continue
    return raw.decode("latin-1", errors="replace")


def strip_comments(src):
    """剥掉 // 与 /* */ 注释，避免把注释里的示例误报。

    保留行结构（换行数量不变），便于报行号。
    """
    out = []
    i = 0
    n = len(src)
    in_block = False
    in_line = False
    in_str = None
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
        if in_str:
            out.append(c)
            if c == "\\":
                if nxt:
                    out.append(nxt)
                    i += 2
                    continue
            elif c == in_str:
                in_str = None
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
        if c in "\"'":
            in_str = c
            out.append(c)
            i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def iter_functions(src):
    """粗粒度地切出「函数体」：以 `{` 起、配平 `}` 止。

    返回 (起点偏移, 函数体文本)。

    ⚠️ 精度要求：必须能区分**函数体**与**内层控制流块**。若只按
    `if (...) {` 这种内层块切分，会把「解析点所在的内层块」当成整个作用域，
    于是后续的消费语句落在块外、被误判为未消费。
    这里一次性配平全部大括号，产出每个块的跨度供上层挑选。
    """
    n = len(src)
    # 先建立「每个 `{` 的配平终点」映射
    stack = []
    span = {}
    for i, c in enumerate(src):
        if c == "{":
            stack.append(i)
        elif c == "}" and stack:
            s = stack.pop()
            span[s] = i
    for start, end in span.items():
        # 只要最内层：即 start 与 end 之间没有再配平的独立顶层块被本函数包含
        yield start, src[start:end + 1]


def line_of(src, offset):
    return src.count("\n", 0, offset) + 1


# ---------------------------------------------------------------- 各不变量

def check_parse_tuple(src, path):
    """返回 (fails, warns, counters)。

    counters: {'fmt_with_len': N, 'length_consumed': N, 'hardcoded': N}
    """
    fails = []
    warns = []
    counters = {"fmt_with_len": 0, "length_consumed": 0, "hardcoded": 0}

    for m in RE_PARSETUPLE.finditer(src):
        # 取这条语句（到匹配的右括号）
        seg_start = m.end()
        depth = 1
        i = seg_start
        while i < len(src) and depth:
            if src[i] == "(":
                depth += 1
            elif src[i] == ")":
                depth -= 1
            i += 1
        call = src[seg_start:i]
        line = line_of(src, m.start())

        # 找格式串（第一个字符串字面量）
        fmt_m = re.search(r'"((?:[^"\\]|\\.)*)"', call)
        if not fmt_m:
            continue
        fmt = fmt_m.group(1)

        # 形参名（格式串之后的标识符列表）
        args_str = call[fmt_m.end():]
        args = re.findall(r"&\s*([A-Za-z_]\w*)", args_str)

        # 逐个格式单元扫描：遇到 '#' 结尾的单元，其后紧跟的实参就是长度形参
        units = re.findall(r"[yzs#et|ipObBhHlLqdn]|\S", "")
        # 手工按顺序遍历格式串
        arg_idx = 0
        j = 0
        while j < len(fmt):
            c = fmt[j]
            # 跳过长度前缀（如 16s）与修饰
            if c == "|":
                j += 1
                continue
            if c in "0123456789":
                while j < len(fmt) and fmt[j] in "0123456789":
                    j += 1
                continue
            if c in "yzs":
                # s# / y# / z# 吃 (char*, Py_ssize_t)
                if j + 1 < len(fmt) and fmt[j + 1] == "#":
                    counters["fmt_with_len"] += 1
                    arg_idx += 1  # 缓冲指针
                    if arg_idx < len(args):
                        len_name = args[arg_idx]
                        # 该形参是否被消费（出现在非 & 的表达式里）
                        consumed = re.search(
                            r"(?<!&)\b" + re.escape(len_name) + r"\b", args_str
                        ) or re.search(
                            r"(?<!&)\b" + re.escape(len_name) + r"\b", call
                        )
                        # 在整个文件里找该函数体内是否用到了它
                        used = _len_used_in_enclosing(src, m.start(), len_name)
                        if used:
                            counters["length_consumed"] += 1
                        else:
                            fails.append(
                                (
                                    path,
                                    line,
                                    "LENGTH_CONSUMED",
                                    "格式串含 '%s#'，长度形参 `%s` 在函数体内未被使用"
                                    "（疑似被写死常量替代）" % (c, len_name),
                                )
                            )
                    arg_idx += 1
                    j += 2
                    continue
                arg_idx += 1
                j += 1
                continue
            if c in "et":
                # es/et 吃两个 C 实参
                arg_idx += 2
                j += 2
                continue
            if c in "diplkn":
                arg_idx += 1
                j += 1
                continue
            arg_idx += 1
            j += 1

    # 不变量 B：std::string(buf, 常量)
    for hm in RE_HARDCODED_CTOR.finditer(src):
        buf_name = hm.group(1)
        const = hm.group(2)
        # 只关心「buf 名来自本文件的某个 y#/s# 实参」的情形
        if not re.search(r"&\s*" + re.escape(buf_name) + r"\b", src):
            continue
        # 且该解析点确实用了 y#/s#
        if not re.search(
            r'PyArg_ParseTuple\s*\([^)]*"[^"]*[yzs]#[^"]*"[^)]*&\s*'
            + re.escape(buf_name)
            + r"\b",
            src,
            re.S,
        ):
            continue
        counters["hardcoded"] += 1
        fails.append(
            (
                path,
                line_of(src, hm.start()),
                "NO_HARDCODED_BUF_CTOR",
                "`std::string(%s, %s)`：缓冲 `%s` 由 `y#/s#` 提供，"
                "长度却被写死为 %s（应使用解析到的 length）"
                % (buf_name, const, buf_name, const),
            )
        )

    # 不变量 C：length 形参类型
    for m in re.finditer(
        r"Py_ssize_t\s+(\w+)|(int|unsigned\s+int|unsigned)\s+(\w+)\s*;", src
    ):
        pass  # 逐处在上层用声明上下文判断，见 _check_len_type

    return fails, warns, counters


def _len_used_in_enclosing(src, offset, name):
    """判断 name 是否在**解析点所在的函数体**内被当作值使用。

    ⚠️ 关键精度点：不能取「包含 offset 的任意块」——`if (!PyArg_ParseTuple(...))
    { return NULL; }` 这个内层块本身就包含解析点，但它里面不含后续消费语句，
    取它会永远判「未消费」。正确做法是取**最外层的、最贴近 offset 的
    函数级块**：即所有包含 offset 的块中，**跨度最大**的那个（≈ 整个函数体）。

    同时排除两类非消费出现：
      - 取地址（前一个非空字符是 `&`）
      - 声明（同一行的类型关键字后紧跟它，再跟 `;`）
    """
    best = None
    for start, body in iter_functions(src):
        if start <= offset < start + len(body):
            if best is None or len(body) > len(best):
                best = body
    scope = best if best is not None else src

    for um in re.finditer(r"\b" + re.escape(name) + r"\b", scope):
        p = um.start()
        # 前一个非空字符是 & -> 取地址，不算消费
        k = p - 1
        while k >= 0 and scope[k] in " \t":
            k -= 1
        if k >= 0 and scope[k] == "&":
            continue
        # 声明判定：从最近的语句边界（; / { / } / 换行）到 p 这一段，
        # 若形如「<类型关键字> <name>」则该出现是声明，不是消费。
        # ⚠️ 不能要求「整行只有一条声明」——`char* buf; Py_ssize_t length;`
        # 这种一行多声明极常见，用整行匹配会漏判，把声明当成消费。
        b = p - 1
        while b >= 0 and scope[b] not in ";{}\n":
            b -= 1
        seg = scope[b + 1:p]
        if re.search(
            r"(^|\s)(Py_ssize_t|size_t|ssize_t|int|unsigned\s+int|unsigned|long|"
            r"short|char|float|double|auto|bool|uint\d+_t|int\d+_t)\s*\**\s*$",
            seg,
        ):
            continue
        return True
    return False


def check_len_type(src, path):
    """不变量 C：y#/s# 对应的 length 形参应为 Py_ssize_t。

    判据来源：函数内先出现 `Py_ssize_t <name>;` 或 `<int-type> <name>;`，
    且该 name 后来出现在 `y#`/`s#` 的实参位置。
    """
    warns = []
    decls = {}
    for m in re.finditer(
        r"^\s*(Py_ssize_t|size_t|int|unsigned\s+int|unsigned|long)\s+([A-Za-z_]\w*)\s*;",
        src,
        re.M,
    ):
        decls[m.group(2)] = (m.group(1), line_of(src, m.start()))

    # 找出所有 y#/s# 的长度实参名
    for m in RE_PARSETUPLE.finditer(src):
        seg_start = m.end()
        depth = 1
        i = seg_start
        while i < len(src) and depth:
            if src[i] == "(":
                depth += 1
            elif src[i] == ")":
                depth -= 1
            i += 1
        call = src[seg_start:i]
        fmt_m = re.search(r'"((?:[^"\\]|\\.)*)"', call)
        if not fmt_m:
            continue
        fmt = fmt_m.group(1)
        if "#" not in fmt:
            continue
        args = re.findall(r"&\s*([A-Za-z_]\w*)", call[fmt_m.end():])
        # 简化：找到格式串里 '# ' 前的 s/y/z 序号，取对应实参
        idx = 0
        j = 0
        while j < len(fmt):
            c = fmt[j]
            if c in "0123456789":
                while j < len(fmt) and fmt[j] in "0123456789":
                    j += 1
                continue
            if c == "|":
                j += 1
                continue
            if c in "yzs" and j + 1 < len(fmt) and fmt[j + 1] == "#":
                idx += 1
                if idx < len(args):
                    nm = args[idx]
                    if nm in decls:
                        ty, ln = decls[nm]
                        if ty != "Py_ssize_t":
                            warns.append(
                                (
                                    path,
                                    ln,
                                    "WRONG_LEN_TYPE",
                                    "长度形参 `%s` 声明为 `%s`（应为 `Py_ssize_t`）"
                                    % (nm, ty),
                                )
                            )
                idx += 1
                j += 2
                continue
            if c in "et":
                idx += 2
                j += 2
                continue
            idx += 1
            j += 1
    return warns


# ---------------------------------------------------------------- 主流程

def scan_file(path):
    src = strip_comments(read_text(path))
    fails, _warns, counters = check_parse_tuple(src, path)
    warns = check_len_type(src, path)
    return fails, warns, counters


def run_scan(root):
    total = {"fmt_with_len": 0, "length_consumed": 0, "hardcoded": 0}
    all_fails = []
    all_warns = []
    files = 0
    for dirpath, _dirs, names in os.walk(root):
        # 跳过第三方与 OpenSSL 头
        if "include" in dirpath.split(os.sep) or "third_party" in dirpath.split(os.sep):
            continue
        for nm in names:
            if not nm.endswith((".cpp", ".h", ".hpp")):
                continue
            p = os.path.join(dirpath, nm)
            f, w, c = scan_file(p)
            files += 1
            for k in total:
                total[k] += c.get(k, 0)
            all_fails.extend(f)
            all_warns.extend(w)
    return files, total, all_fails, all_warns


# ---------------------------------------------------------------- 自检

SELFTEST_CASES = [
    # (名称, 源码, 期望是否 FAIL)
    (
        "正常：y# 的 length 被用于构造",
        """
        static PyObject* f(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "Oy#", &o, &buf, &length)) return NULL;
            std::string s2 = std::string(buf, static_cast<size_t>(length));
            return NULL;
        }
        """,
        False,
    ),
    (
        "缺陷：y# 的 length 被写死 16",
        """
        static PyObject* f(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "Oy#", &o, &buf, &length)) return NULL;
            Pair.T = std::string(buf, 16);
            return NULL;
        }
        """,
        True,
    ),
    (
        "正常：s# 的 length 用于 assign",
        """
        static PyObject* g(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "s#", &buf, &length)) return NULL;
            dst.assign(buf, static_cast<size_t>(length));
            return NULL;
        }
        """,
        False,
    ),
    (
        "正常：无 # 的格式串不受本守门器管辖",
        """
        static PyObject* h(PyObject* s, PyObject* a) {
            char* buf;
            if (!PyArg_ParseTuple(a, "s", &buf)) return NULL;
            return NULL;
        }
        """,
        False,
    ),
    (
        "对抗：注释里的 std::string(buf, 16) 不算违规",
        """
        static PyObject* i2(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "y#", &buf, &length)) return NULL;
            // 历史写法 std::string(buf, 16) 已废弃
            dst.assign(buf, static_cast<size_t>(length));
            return NULL;
        }
        """,
        False,
    ),
    (
        "对抗：y# 用了 length 但另有写死常量（仍应 FAIL）",
        """
        static PyObject* j2(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "y#", &buf, &length)) return NULL;
            dst.assign(buf, static_cast<size_t>(length));
            other = std::string(buf, 16);
            return NULL;
        }
        """,
        True,
    ),
    (
        "对抗：# 在格式串中段（先 s 后 y#）",
        """
        static PyObject* k2(PyObject* s, PyObject* a) {
            char* n1; char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "sy#", &n1, &buf, &length)) return NULL;
            dst.assign(buf, static_cast<size_t>(length));
            return NULL;
        }
        """,
        False,
    ),
    (
        "对抗：allman 风格的多行调用",
        """
        static PyObject* l2(PyObject* s, PyObject* a)
        {
            char* buf;
            Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "y#", &buf, &length))
                return NULL;
            dst.assign(buf, static_cast<size_t>(length));
            return NULL;
        }
        """,
        False,
    ),
    (
        "对抗：模板实参含 > 不干扰 std::string 匹配",
        """
        static PyObject* m2(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "y#", &buf, &length)) return NULL;
            std::vector<std::string> v = std::string(buf, 16);
            (void)v;
            return NULL;
        }
        """,
        True,
    ),
    (
        "对抗：LENGTH_CONSUMED —— 两个函数，只有前一个消费了同名 length",
        """
        static PyObject* f1(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "y#", &buf, &length)) return NULL;
            dst.assign(buf, static_cast<size_t>(length));
            return NULL;
        }
        static PyObject* f2(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "y#", &buf, &length)) return NULL;
            dst2.assign(buf, 16);
            return NULL;
        }
        """,
        True,
    ),
    (
        "对抗：LENGTH_CONSUMED —— 消费语句在解析点之后的块外",
        """
        static PyObject* f3(PyObject* s, PyObject* a) {
            char* buf; Py_ssize_t length;
            if (!PyArg_ParseTuple(a, "y#", &buf, &length)) {
                return NULL;
            }
            other = 1;
            return NULL;
        }
        static PyObject* f4(PyObject* s, PyObject* a) {
            char* buf2; Py_ssize_t length2;
            if (!PyArg_ParseTuple(a, "y#", &buf2, &length2)) return NULL;
            dst.assign(buf2, static_cast<size_t>(length2));
            return NULL;
        }
        """,
        True,
    ),
]


def selftest():
    ok = 0
    bad = 0
    for name, code, want_fail in SELFTEST_CASES:
        tmp = os.path.join(
            os.path.dirname(os.path.abspath(__file__)), "_selftest_pybuf_len.cpp"
        )
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(code)
        try:
            fails, _warns, _c = scan_file(tmp)
            got_fail = len(fails) > 0
            status = "OK " if got_fail == want_fail else "BAD"
            if got_fail == want_fail:
                ok += 1
            else:
                bad += 1
            print(
                "  [%s] %-46s want_fail=%-5s got=%-5s"
                % (status, name, want_fail, got_fail)
            )
            if got_fail != want_fail:
                for x in fails:
                    print("        诊断:", x[2], x[3])
        finally:
            if os.path.exists(tmp):
                os.remove(tmp)

    print("\n自检：%d/%d 通过" % (ok, ok + bad))
    return 0 if bad == 0 else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--root", default=APP_DIR)
    args = ap.parse_args()

    if args.selftest:
        return selftest()

    print("=== 自检 ===")
    rc = selftest()
    print()
    print("=== 实扫 ===")
    files, total, fails, warns = run_scan(args.root)
    print("扫描文件数      : %d" % files)
    print("发现 y#/s# 格式串: %d" % total["fmt_with_len"])
    print("其中 length 被消费: %d" % total["length_consumed"])
    print("写死常量构造     : %d" % total["hardcoded"])

    # 不变量 D：地板
    FLOOR = 1
    if total["fmt_with_len"] < FLOOR:
        print("\nFAIL[FLOOR] 扫描面塌陷：只找到 %d 个带长度的格式串（期望 >= %d）"
              % (total["fmt_with_len"], FLOOR))
        return 2

    for p, ln, code, msg in fails:
        print("FAIL[%s] %s:%d  %s" % (code, p, ln, msg))
    for p, ln, code, msg in warns:
        print("WARN[%s] %s:%d  %s" % (code, p, ln, msg))

    print("\nFAIL=%d WARN=%d" % (len(fails), len(warns)))
    if rc != 0:
        print("注意：自检未全通过")
        return 2
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
