# -*- coding: utf-8 -*-
"""从真身 init.py 逐字抽取 MCP 打包链，产出 C++ 对照用例表。

期望值来源（**禁手写**）：
  * `neox_hash`（含 `_rol32/_reduce_B/_reduce_C/_neox_round/_neox_finalize`）
  * `_init_rotor` / `encode_mcs` / `encode_redirect_mcs`
  * `_to_signed32` / `_dir_basename` / `_resolve_output_path` / `_default_cache_dir`
  * `pack_mcp`（整函数真跑：注入 fake os / fake open / 桩化的 _compile_or_cache）

桩：
  rotor  -> 转发 tools/rotor_ref_cli（真身 rotormodule.c 的逐字切片编译产物）
  os     -> FakeOs（walk / path.* 全部由用例数据驱动）
  open   -> 捕获写入的 BytesIO（pack_mcp 只写不读）
  _time  -> time() 返回固定值，保证两侧 timestamp 一致

⚠ `compile_py` 刻意**不在**本对照的范围内：`marshal.dumps` 的字节与解释器版本
  强绑定，跨版本比较没有意义。对照实验改为让真身产出 marshal 字节、C++ 侧用
  PackFromMarshaled 消费同一批字节，从而只比「编码 + 布局 + 二进制写出」。

输出：tools/_mcp_packer_cases.inc
"""

import ast
import binascii
import io
import os
import subprocess
import sys
import types

INIT_PY = r"E:/source_code/Vector_312/Launcher/Vector-Android-Launcher/source/init.py"
_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_ROTOR_CLI = os.path.join(_ROOT, "build", "rotor_ref_cli.exe")

# 固定的打包时间戳（真身 `_time.time()`）—— 两侧必须一致才能比字节
FIXED_TIMESTAMP = 1748429465.25


def die(msg):
    sys.stderr.write("FATAL: %s\n" % msg)
    raise SystemExit(1)


def extract(src, name):
    tree = ast.parse(src)
    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.ClassDef)) and node.name == name:
            seg = ast.get_source_segment(src, node)
            if not seg:
                die("empty segment: %s" % name)
            return seg
    die("not found: %s" % name)


# --------------------------------------------------------------------------
# rotor 桩（与 _gen_mcp_rpc_cases.py 同款）
# --------------------------------------------------------------------------
class _RotorStub(object):
    def __init__(self, key):
        self._key_hex = binascii.hexlify(
            key.encode("utf-8") if isinstance(key, str) else key).decode("ascii")

    def _run(self, data, mode):
        line = self._key_hex + "\t" + binascii.hexlify(data).decode("ascii") + "\t" + mode + "\n"
        proc = subprocess.run([_ROTOR_CLI], input=line.encode("ascii"), capture_output=True)
        if proc.returncode != 0:
            die("rotor_ref_cli failed: " + proc.stderr.decode("utf-8", "replace"))
        return binascii.unhexlify(proc.stdout.decode("ascii").strip())

    def encrypt(self, data):
        return self._run(data, "e")

    def decrypt(self, data):
        return self._run(data, "d")


rotor_stub = types.SimpleNamespace(newrotor=lambda key: _RotorStub(key))


# --------------------------------------------------------------------------
# FakeOs / FakeOpen
# --------------------------------------------------------------------------
class _FakePath(object):
    def __init__(self, files):
        self._files = files

    @staticmethod
    def abspath(p):
        return p

    @staticmethod
    def isdir(_p):
        return True

    @staticmethod
    def exists(_p):
        return False            # 强制走「重编」分支，绕开增量缓存

    @staticmethod
    def join(*parts):
        return "/".join(x.replace("\\", "/").rstrip("/") for x in parts if x != "")

    @staticmethod
    def relpath(a, b):
        return os.path.relpath(a.replace("\\", "/"), b.replace("\\", "/")).replace("\\", "/")

    @staticmethod
    def basename(p):
        return os.path.basename(p.replace("\\", "/").rstrip("/"))


class _FakeOs(object):
    def __init__(self, files):
        self.path = _FakePath(files)
        self._files = list(files)

    def walk(self, _root):
        groups = {}
        for fp in self._files:
            d = os.path.dirname(fp).replace("\\", "/")
            groups.setdefault(d, []).append(os.path.basename(fp))
        for d in sorted(groups):
            yield (d, [], groups[d])


class _CaptureWriter(object):
    def __init__(self):
        self.buf = io.BytesIO()

    def write(self, b):
        self.buf.write(b)

    def close(self):
        pass


# --------------------------------------------------------------------------
# 真身装载
# --------------------------------------------------------------------------
class Packer(object):
    def __init__(self):
        with open(INIT_PY, "r", encoding="utf-8") as f:
            self.src = f.read()

        self.neox_ns = {"struct": __import__("struct")}
        for fn in ("_rol32", "_reduce_B", "_reduce_C", "_neox_round", "_neox_finalize", "neox_hash"):
            exec(compile(extract(self.src, fn), "<%s>" % fn, "exec"), self.neox_ns)

        self.enc_ns = {
            "zlib": __import__("zlib"),
            "struct": __import__("struct"),
            "rotor": rotor_stub,
        }
        exec(compile(extract(self.src, "_init_rotor"), "<_init_rotor>", "exec"), self.enc_ns)
        self.enc_ns["_rot"] = self.enc_ns["_init_rotor"]()
        exec(compile(extract(self.src, "encode_mcs"), "<encode_mcs>", "exec"), self.enc_ns)
        exec(compile(extract(self.src, "encode_redirect_mcs"), "<encode_redirect_mcs>", "exec"), self.enc_ns)

        self.util_ns = {"os": __import__("os"), "SCRIPTS_DIR": "", "sys": sys}
        for fn in ("_to_signed32", "_dir_basename", "_resolve_output_path", "_default_cache_dir"):
            exec(compile(extract(self.src, fn), "<%s>" % fn, "exec"), self.util_ns)

        self.pack_src = extract(self.src, "pack_mcp")

    # ---- 各纯函数 ----
    def neox_hash(self, s):
        return self.neox_ns["neox_hash"](s) & 0xFFFFFFFF

    def encode_mcs(self, data):
        return self.enc_ns["encode_mcs"](data)

    def encode_redirect(self, data):
        return self.enc_ns["encode_redirect_mcs"](data)

    def util(self, fn, *a):
        return self.util_ns[fn](*a)

    # ---- pack_mcp 全流程 ----
    def run_pack(self, py_files, sign=""):
        """py_files = ['redirect.py', 'pkg/util.py', ...]；返回 (ok, mcp_bytes, encoded_map)。

        encoded_map: mcs_rel -> (enc_data, origin_len)，与 C++ 侧 PackInput 对齐。
        """
        abs_files = ["/src/" + p for p in py_files]
        encoded_map = {}

        def fake_compile_or_cache(full_path, rel_py, cache_dir, force_rebuild, link_table):
            mcs_rel = rel_py[:-3] + ".mcs"
            enc = ("ENC:" + rel_py).encode("utf-8")
            origin_len = len(rel_py) + 7
            # 键用 rel_py：C++ 侧 PackInput 也是按 rel_py 组织
            encoded_map[rel_py] = (enc, origin_len)
            return mcs_rel, enc, origin_len, False

        writer = _CaptureWriter()
        ns = {
            "os": _FakeOs(abs_files),
            "struct": __import__("struct"),
            "zlib": __import__("zlib"),
            "_log": lambda *a, **k: None,
            "_time": types.SimpleNamespace(time=lambda: FIXED_TIMESTAMP),
            "open": lambda path, mode="r", *a, **k: writer if "b" in mode else io.StringIO(""),
            "MCPK_SIG": 0x4B50434D,
            "LINK_TABLE_NAME": "_link.ilk",
            "CORE_MCP_NAME": "vanilla.mcp",
            "LOG_INFO": 1, "LOG_WARN": 2, "LOG_ERROR": 4,
            "_compile_or_cache": fake_compile_or_cache,
            "_load_link_table": lambda cache_dir: {},
            "_save_link_table": lambda cache_dir, table: None,
            "_default_cache_dir": lambda sd: "cache/src_bin",
            "_to_signed32": self.util_ns["_to_signed32"],
            "neox_hash": self.neox_ns["neox_hash"],
        }
        exec(compile(self.pack_src, "<pack_mcp>", "exec"), ns)
        ok = ns["pack_mcp"]("/src", "/out.mcp", sign, "cache/src_bin", True)
        return ok, writer.buf.getvalue(), encoded_map


# --------------------------------------------------------------------------
# 用例
# --------------------------------------------------------------------------
NEOX_INPUTS = [
    "",
    "a",
    "ab",
    "abc",
    "abcd",
    "abcde",
    "redirect.py",
    "pkg/util.py",
    "pkg/pkg/__init__.py",
    "main",
    "\u4e2d\u6587\u540d.py",
    "x" * 130,
]

ENCODE_BLOBS = [
    b"",
    b"a",
    b"abcd",
    bytes(range(256)),
    bytes((i * 7 + 13) & 0xFF for i in range(1000)),
    b"# -*- coding: utf-8 -*-\nprint('hello world')\n" * 20,
    bytes((i // 3) & 0xFF for i in range(130)),
]

DIR_BASENAME_CASES = ["source", "source/", "a\\b\\c", "a/b/c/", "/", "x/"]
RESOLVE_CASES = [("source", ""), ("source", "out.mcp"), ("a/b/", "")]
CACHE_CASES = ["source", "a/b/"]
SIGNED_CASES = [0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x4B50434D]

# ⚠ sign 必须是 **bytes**：真身 `_do_mcp_compile` 的 `--sign` 分支拿到的是 str，
#   而 `pack_mcp` 把它原样写进 `open(...,'wb')` ⇒ 真身走 --sign 会 TypeError。
#   只有 `--sign_file`（读 bytes）这条路径可用，故用例统一用 bytes。
PACK_CASES = [
    ("redirect_only", ["redirect.py"], b""),
    ("two_root_files", ["redirect.py", "main.py"], b""),
    ("nested_dirs", ["redirect.py", "pkg/util.py", "pkg/pkg/__init__.py", "z.py"], b""),
    ("with_sign", ["redirect.py", "main.py"], b"SIGNED"),
    ("deep_and_many", ["redirect.py", "a/x.py", "a/y.py", "b/z.py", "b/w.py", "c.py"], b""),
]


# --------------------------------------------------------------------------
# 输出
# --------------------------------------------------------------------------
def cstr(s):
    out = ['"']
    for ch in s:
        if ch == '\\':
            out.append('\\\\')
        elif ch == '"':
            out.append('\\"')
        elif ch == '\n':
            out.append('\\n')
        elif ch == '\t':
            out.append('\\t')
        elif ord(ch) < 0x20:
            out.append('\\x%02x' % ord(ch))
        else:
            out.append(ch)
    out.append('"')
    return ''.join(out)


def main():
    if not os.path.exists(_ROTOR_CLI):
        die("rotor_ref_cli.exe not found: " + _ROTOR_CLI)
    p = Packer()

    L = []
    L.append("// 自动生成，请勿手改 —— 由 tools/_gen_mcp_packer_cases.py 从真身 init.py 派生")
    L.append("#pragma once")
    L.append("#include <string>")
    L.append("#include <vector>")
    L.append("")

    # neox_hash
    L.append("struct PackHashCase { const char* in; unsigned int expect; };")
    L.append("static const PackHashCase kNeoxHashCases[] = {")
    for s in NEOX_INPUTS:
        L.append("    { %s, %uu }," % (cstr(s), p.neox_hash(s)))
    L.append("};")
    L.append("static const int kNeoxHashCaseCount = (int)(sizeof(kNeoxHashCases)/sizeof(kNeoxHashCases[0]));")
    L.append("")

    # encode_mcs / encode_redirect_mcs
    L.append("struct PackHexCase { const char* in_hex; const char* expect_hex; };")
    L.append("static const PackHexCase kEncodeMcsCases[] = {")
    for b in ENCODE_BLOBS:
        L.append("    { %s, %s }," % (cstr(binascii.hexlify(b).decode()), cstr(binascii.hexlify(p.encode_mcs(b)).decode())))
    L.append("};")
    L.append("static const int kEncodeMcsCaseCount = (int)(sizeof(kEncodeMcsCases)/sizeof(kEncodeMcsCases[0]));")
    L.append("")
    L.append("static const PackHexCase kEncodeRedirectCases[] = {")
    for b in ENCODE_BLOBS:
        L.append("    { %s, %s }," % (cstr(binascii.hexlify(b).decode()), cstr(binascii.hexlify(p.encode_redirect(b)).decode())))
    L.append("};")
    L.append("static const int kEncodeRedirectCaseCount = (int)(sizeof(kEncodeRedirectCases)/sizeof(kEncodeRedirectCases[0]));")
    L.append("")

    # 字符串/整数工具
    L.append("struct PackStr1Case { const char* in; const char* expect; };")
    L.append("static const PackStr1Case kDirBasenameCases[] = {")
    for s in DIR_BASENAME_CASES:
        L.append("    { %s, %s }," % (cstr(s), cstr(p.util("_dir_basename", s))))
    L.append("};")
    L.append("static const int kDirBasenameCaseCount = (int)(sizeof(kDirBasenameCases)/sizeof(kDirBasenameCases[0]));")
    L.append("")

    L.append("struct PackStr2Case { const char* a; const char* b; const char* expect; };")
    L.append("static const PackStr2Case kResolveCases[] = {")
    for a, b in RESOLVE_CASES:
        L.append("    { %s, %s, %s }," % (cstr(a), cstr(b), cstr(p.util("_resolve_output_path", a, b))))
    L.append("};")
    L.append("static const int kResolveCaseCount = (int)(sizeof(kResolveCases)/sizeof(kResolveCases[0]));")
    L.append("")
    # 真身 `_default_cache_dir` 用 os.path.join ⇒ 分隔符平台相关；它只用于定位缓存目录，
    # 分隔符不影响语义。归一到正斜杠域，与 C++ 侧（以及其余用例）保持一致。
    L.append("static const PackStr1Case kCacheDirCases[] = {")
    for s in CACHE_CASES:
        L.append("    { %s, %s }," % (cstr(s), cstr(p.util("_default_cache_dir", s).replace("\\", "/"))))
    L.append("};")
    L.append("static const int kCacheDirCaseCount = (int)(sizeof(kCacheDirCases)/sizeof(kCacheDirCases[0]));")
    L.append("")

    L.append("struct PackSignedCase { unsigned int in; int expect; };")
    L.append("static const PackSignedCase kSigned32Cases[] = {")
    for v in SIGNED_CASES:
        L.append("    { %uu, %d }," % (v, p.util("_to_signed32", v)))
    L.append("};")
    L.append("static const int kSigned32CaseCount = (int)(sizeof(kSigned32Cases)/sizeof(kSigned32Cases[0]));")
    L.append("")

    # pack_mcp 端到端
    L.append("struct PackLayoutFile { const char* rel_py; const char* enc_hex; unsigned int origin_len; };")
    L.append("struct PackLayoutCase { const char* name; std::vector<PackLayoutFile> files; const char* sign_hex; const char* expect_mcp_hex; };")
    L.append("static const PackLayoutCase kPackCases[] = {")
    for name, files, sign in PACK_CASES:
        ok, mcp, enc_map = p.run_pack(files, sign)
        if not ok:
            die("真身 pack_mcp 失败: %s" % name)
        # ⚠ 按真身喂入顺序（即 py_files 顺序）导出，使两侧 encoded 的插入序一致；
        #   两张表最终按 neox_hash 稳定排序，插入序只在 hash 冲突时才有影响。
        items = []
        for rel_py in files:
            enc, origin = enc_map[rel_py]
            items.append("{%s, %s, %uu}" % (cstr(rel_py), cstr(binascii.hexlify(enc).decode()), origin))
        files_lit = "{ " + ", ".join(items) + " }" if items else "{}"
        L.append("    { %s, %s, %s, %s }," % (
            cstr(name), files_lit,
            cstr(binascii.hexlify(sign).decode()),
            cstr(binascii.hexlify(mcp).decode())))
    L.append("};")
    L.append("static const int kPackCaseCount = (int)(sizeof(kPackCases)/sizeof(kPackCases[0]));")
    L.append("")
    L.append("static const double kPackFixedTimestamp = %.10f;" % FIXED_TIMESTAMP)
    L.append("")

    sys.stdout.write("\n".join(L))


if __name__ == "__main__":
    main()
