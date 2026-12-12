#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 RPC 对照用例（期望值来自 Python 真身 source/init.py 的 _on_rpc）。

真身：Launcher/Vector-Android-Launcher/source/init.py
本脚本用 AST 从真身里**逐字抽取**下列函数并 exec（不拷贝、不改写）：
    _mcp_init_rotor / _mcp_reverse_data / _mcp_rotor_decrypt /
    _get_calc_check_num / _mcp_check_num / _on_rpc

注入的桩：
    rotor     -> 转发给 tools/rotor_ref_cli（真身 rotormodule.c 的逐字切片编译产物）
    setting   -> 用例参数（uid / playerid / engine_version / patch_version）
    utility   -> identity（decrypt_with_tail / encrypt_with_tail 原样返回）
                 ⚠ 真身的 utility 就是 C++ Easy 实现的 Python 包装，本无第二实现；
                   故 GetStartType 只对照**编排**（字段替换/顺序/hex 大小写/重打包），
                   加解密本身由既有 C++ Easy 提供。
    engine    -> 收集 rpc() 发出的字节 与 trigger() 的事件
    _log      -> no-op

输出：可直接 #include 的 C++ 用例表（stdout）。
用法：python tools/_gen_mcp_rpc_cases.py > tools/_mcp_rpc_cases.inc
"""
import ast
import binascii
import hashlib
import importlib.util
import os
import struct
import subprocess
import sys
import types
import zlib

_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---- 真身路径（与 _gen_rc4_vectors.py 同口径：多候选，取第一个存在的）----
_SRC_CANDIDATES = [
    os.path.join(_ROOT, "..", "Launcher", "Vector-Android-Launcher", "source"),
    os.path.join(_ROOT, "Launcher", "Vector-Android-Launcher", "source"),
    os.path.join(_ROOT, "..", "..", "Launcher", "Vector-Android-Launcher", "source"),
]
_SRC = next((os.path.normpath(p) for p in _SRC_CANDIDATES if os.path.isdir(p)), None)
if _SRC is None:
    sys.stderr.write("reference source dir not found; tried:\n")
    for p in _SRC_CANDIDATES:
        sys.stderr.write("  " + os.path.normpath(p) + "\n")
    sys.exit(2)

_INIT_PY = os.path.join(_SRC, "init.py")
_ROTOR_CLI = os.path.join(_ROOT, "build", "rotor_ref_cli.exe")
if not os.path.exists(_INIT_PY):
    sys.stderr.write("init.py not found: " + _INIT_PY + "\n")
    sys.exit(2)
if not os.path.exists(_ROTOR_CLI):
    sys.stderr.write("rotor_ref_cli not found (先跑 mcp_rpc_equiv_test.sh 的构建步骤): " + _ROTOR_CLI + "\n")
    sys.exit(2)

# ---- 加载真身 umsgpack / RC4 ----
def _load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod

umsgpack = _load_module("_ref_umsgpack", os.path.join(_SRC, "umsgpack.py"))
umsgpack.compatibility = True          # 真身 init.py 顶部就是这么设的
_rc4 = _load_module("_ref_rc4", os.path.join(_SRC, "RC4.py"))
rc4_decrypt = _rc4.rc4_decrypt


# ---- rotor 桩：转发给真身切片编译出的 CLI ----
class _RotorStub(object):
    def __init__(self, key):
        # 真身 rotor.newrotor 取 str 的 UTF-8 字节作为密钥材料
        self._key_hex = binascii.hexlify(
            key.encode("utf-8") if isinstance(key, str) else key
        ).decode("ascii")

    def _call(self, data, mode):
        line = self._key_hex + "\t" + binascii.hexlify(data).decode("ascii") + "\t" + mode + "\n"
        proc = subprocess.run([_ROTOR_CLI], input=line.encode("ascii"), capture_output=True)
        out = proc.stdout.decode("ascii", "replace").strip()
        if not out or out.startswith("ERR"):
            raise RuntimeError("rotor_ref_cli failed: " + out + " / " + proc.stderr.decode("utf-8", "replace"))
        return binascii.unhexlify(out)

    def decrypt(self, data):
        return self._call(data, "d")

    def encrypt(self, data):
        return self._call(data, "e")


rotor_stub = types.SimpleNamespace(newrotor=lambda key: _RotorStub(key))


# ---- engine / setting / utility / _log 桩 ----
class _EngineStub(object):
    def __init__(self):
        self.rpc_calls = []
        self.triggers = []

    def rpc(self, data):
        self.rpc_calls.append(bytes(data))

    def trigger(self, name, *args):
        self.triggers.append((name, args))


class _SettingStub(object):
    def __init__(self, uid, player_id, engine_version, patch_version):
        self._uid = uid
        self._pid = player_id
        self._ev = engine_version
        self._pv = patch_version

    def get_uid(self):
        return self._uid

    def get_playerid(self):
        return self._pid

    def get_engine_version(self):
        return self._ev

    def get_patch_version(self):
        return self._pv


_UTILITY_IDENTITY = types.SimpleNamespace(
    decrypt_with_tail=lambda b: b,
    encrypt_with_tail=lambda b: b,
)


# ---- 从真身逐字抽取函数并 exec ----
_WANT = [
    "_mcp_init_rotor",
    "_mcp_reverse_data",
    "_mcp_rotor_decrypt",
    "_get_calc_check_num",
    "_mcp_check_num",
    "_on_rpc",
]

_src_text = open(_INIT_PY, "r", encoding="utf-8").read()
_tree = ast.parse(_src_text)
_segs = []
_found = set()
for _node in _tree.body:
    if isinstance(_node, ast.FunctionDef) and _node.name in _WANT:
        _seg = ast.get_source_segment(_src_text, _node)
        if _seg:
            _segs.append(_seg)
            _found.add(_node.name)
_missing = [w for w in _WANT if w not in _found]
if _missing:
    sys.stderr.write("真身函数抽取失败：%s\n" % (", ".join(_missing),))
    sys.exit(2)

_g = {
    "rotor": rotor_stub,
    "rc4_decrypt": rc4_decrypt,
    "umsgpack": umsgpack,
    "hashlib": hashlib,
    "zlib": zlib,
    "binascii": binascii,
    "struct": struct,
    # init.py 顶层的日志常量（真身原值）
    "LOG_INFO": 1,
    "LOG_WARN": 2,
    "LOG_ERROR": 4,
    "_log": lambda level, msg: None,
    # 每次用例替换
    "engine": None,
    "setting": None,
    "utility": _UTILITY_IDENTITY,
}
exec(compile("\n\n\n".join(_segs), _INIT_PY, "exec"), _g)

_on_rpc = _g["_on_rpc"]
_mcp_reverse_data = _g["_mcp_reverse_data"]


# ---- 手工 msgpack 构造（用于覆盖 umsgpack 无法产出的形态：非 UTF-8 raw 等）----
def mp_array(n):
    if n <= 15:
        return bytes([0x90 | n])
    return b"\xdc" + struct.pack(">H", n)


def mp_raw(b):
    """真身 _pack_str(compatibility=True) 的线格式（fixraw / raw16 / raw32）。"""
    n = len(b)
    if n <= 31:
        return bytes([0xA0 | n]) + b
    if n <= 0xFFFF:
        return b"\xda" + struct.pack(">H", n) + b
    return b"\xdb" + struct.pack(">I", n) + b


def mp_bytes(b):
    """真身 _pack_bin 的线格式。"""
    n = len(b)
    if n <= 0xFF:
        return b"\xc4" + bytes([n]) + b
    if n <= 0xFFFF:
        return b"\xc5" + struct.pack(">H", n) + b
    return b"\xc6" + struct.pack(">I", n) + b


# ---- 载荷构造：造一个「合法」的 mcp hex（服务端下发形态）----
def _mcp_unreplace(D):
    """mcp_reverse 的逆：求 x 使 mcp_reverse(x) == D。

    mcp_reverse(x) = reverse( (x[:130] ^ 156) + x[130:] )
    故 reverse(D) 的前 130 字节 = x[:130]^156、其余 = x[130:]。
    """
    if len(D) < 130:
        raise ValueError("plain too short for unreplace")
    r = D[::-1]
    return bytes([c ^ 156 for c in r[:130]]) + r[130:]


def build_mcp_hex(seed, c1, c2):
    """构造 mcp hex：服务端把 plain 经 reverse -> zlib.compress -> rotor.encrypt 下发。"""
    plain = bytearray()
    for i in range(141):
        plain.append((seed * 31 + i * 7) & 0xFF)
    plain.append(len(c1))          # d[141] = size1 - 4
    plain += b"\x00" * 4           # 被跳过的 4 字节
    plain += c1
    plain.append(len(c2))          # d[offset2] = size2 - 4
    plain += b"\x00" * 4
    plain += c2
    plain += b"\x11\x22\x33"
    plain = bytes(plain)

    # 自检：构造必须与真身的 _mcp_reverse_data 反演一致
    if _mcp_reverse_data(_mcp_unreplace(plain)) != plain:
        raise AssertionError("mcp unreplace/reverse self-check failed")

    comp = zlib.compress(_mcp_unreplace(plain))
    packed = _RotorStub(_mcp_init_rotor_key()).encrypt(comp)
    return binascii.hexlify(packed).decode("ascii")


def _mcp_init_rotor_key():
    """真身 _mcp_init_rotor 的密钥字符串（复刻其拼接表达式）。"""
    dn = "j2h56ogodh3sk"
    dt = "=dziaq;"
    df = "|`o=5v7!\"-276"
    return dn * 4 + (dt + dn + df) * 5 + "$" + "@" + dt * 7 + df * 2 + "&" + "]" + "`"


# ---- 用例表 ----
DEFAULT = ("12345", "999", "1.21.50", "20250101")   # uid / player_id / engine_version / patch_version
CASES = []   # (name, payload, uid, player_id, engine_ver, patch_ver)


def add(name, payload, params=DEFAULT):
    CASES.append((name, payload) + tuple(params))


def pseudo(n, seed):
    out = bytearray()
    x = (seed * 2654435761 + 1) & 0xFFFFFFFF
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF
        out.append((x >> 16) & 0xFF)
    return bytes(out)


# 1) 心跳两帧
add("s2c_heartbeat", umsgpack.packb(["S2CHeartBeat", [], None]))
add("set_check_num_null_fields", umsgpack.packb(["GetMCPCheckNum", [None, None], None]))

# 2) GetStartType（hex 字段为 str / bytes；附加字段覆盖 raw16 与非 UTF-8 raw 重打包）
add("get_start_type_str_hex", umsgpack.packb(["GetStartType", ["0011a4b2"], None]))
add("get_start_type_bytes_hex", umsgpack.packb(["GetStartType", [b"0011a4b2"], None]))
add("get_start_type_raw16_extra",
    mp_array(3) + mp_raw(b"GetStartType") + mp_array(2) + mp_raw(b"aabb") + mp_raw(b"x" * 40) + b"\xc0")
add("get_start_type_nonutf8_extra",
    mp_array(3) + mp_raw(b"GetStartType") + mp_array(2) + mp_raw(b"aabb") + mp_raw(b"\xff\xfe\x80") + b"\xc0")
add("get_start_type_bad_hex", umsgpack.packb(["GetStartType", ["zz"], None]))
add("get_start_type_odd_hex", umsgpack.packb(["GetStartType", ["abc"], None]))

# 3) GetMCPCheckNum（反作弊核心）
for _name, _seed, _n1, _n2 in [
    ("set_check_num_empty_c1", 1, 0, 4),
    ("set_check_num_len1", 2, 1, 1),
    ("set_check_num_len31", 3, 31, 31),
    ("set_check_num_len32", 4, 32, 32),
    ("set_check_num_len255", 5, 255, 255),
    ("set_check_num_asym", 6, 200, 7),
]:
    _c1 = pseudo(_n1, _seed * 3 + 1)
    _c2 = pseudo(_n2, _seed * 5 + 2)
    _mcp = build_mcp_hex(_seed, _c1, _c2)
    add(_name, umsgpack.packb(["GetMCPCheckNum", [_mcp, ["salt-" + _name]], None]))

# android 分支（uid > 2^31-1）
_mcp_a = build_mcp_hex(11, pseudo(48, 71), pseudo(16, 73))
add("set_check_num_android_uid",
    umsgpack.packb(["GetMCPCheckNum", [_mcp_a, ["saltA"]], None]),
    ("3000000000", "999", "1.21.50", "20250101"))
# 边界：正好 2^31-1（windows 分支）
add("set_check_num_uid_boundary",
    umsgpack.packb(["GetMCPCheckNum", [_mcp_a, ["saltB"]], None]),
    ("2147483647", "999", "1.21.50", "20250101"))
add("set_check_num_uid_boundary_plus1",
    umsgpack.packb(["GetMCPCheckNum", [_mcp_a, ["saltC"]], None]),
    ("2147483648", "999", "1.21.50", "20250101"))

# salt 非 ASCII / bytes；player_id / 版本号非 ASCII
_mcp_b = build_mcp_hex(21, pseudo(64, 81), pseudo(64, 83))
add("set_check_num_salt_utf8",
    umsgpack.packb(["GetMCPCheckNum", [_mcp_b, ["\u76d0\u503c-test"], None]]))
add("set_check_num_salt_bytes",
    umsgpack.packb(["GetMCPCheckNum", [_mcp_b, [b"salt-bytes"], None]]))
add("set_check_num_version_utf8",
    umsgpack.packb(["GetMCPCheckNum", [_mcp_b, ["s"], None]]),
    ("12345", "999", "1.21.50-\u6d4b\u8bd5", "2025-\u8865\u4e01"))
add("set_check_num_playerid_long",
    umsgpack.packb(["GetMCPCheckNum", [_mcp_b, ["s"], None]]),
    ("12345", "4294967296", "1.21.50", "20250101"))

# 畸形 / 非法
add("set_check_num_bad_hex_mcp", umsgpack.packb(["GetMCPCheckNum", ["zzzz", ["s"]], None]))
add("set_check_num_malformed", umsgpack.packb(["GetMCPCheckNum", ["aabb"], None]))

# 4) c / 未知 / 非数组
add("c_cmd_map", umsgpack.packb(["c", [None, {"uid": 7, "ids": [1, 2, 3]}], None]))
add("c_cmd_scalar", umsgpack.packb(["c", [None, "plain-string"], None]))
add("c_cmd_malformed", umsgpack.packb(["c", [None], None]))
add("unknown_cmd", umsgpack.packb(["NoSuchCommand", [], None]))
add("non_array_payload", umsgpack.packb(12345))
add("empty_array_payload", umsgpack.packb([]))


def run_case(payload, uid, player_id, engine_ver, patch_ver):
    eng = _EngineStub()
    _g["engine"] = eng
    _g["setting"] = _SettingStub(uid, player_id, engine_ver, patch_ver)
    _g["utility"] = _UTILITY_IDENTITY
    raised = ""
    try:
        _on_rpc([payload])
    except Exception as e:                      # 真身在这些位置会抛；C++ 侧改为不抛并记日志
        raised = type(e).__name__ + ": " + str(e)
    return eng.rpc_calls, eng.triggers, raised


_KNOWN_CMDS = {"S2CHeartBeat", "GetStartType", "GetMCPCheckNum", "c"}


def is_recognized(payload):
    """真身是否把这条载荷认成了四条框架命令之一。

    与 C++ 侧 PlanFor 的判据保持一致（都是「resp[0] 命中四条命令名」）：
      * resp 不是数组 / 为空 / resp[0] 非字符串 -> 未识别（真身会抛，C++ 返回 NotMine）
      * 命中命令名但字段畸形 -> 已识别（真身抛在分支内，C++ 返回 Malformed）
    """
    try:
        resp = umsgpack.unpackb(payload)
        cmd = resp[0]
        if isinstance(cmd, bytes):
            cmd = cmd.decode("utf-8")
        return cmd in _KNOWN_CMDS
    except Exception:
        return False


def esc(s):
    return s.replace("\\", "\\\\").replace('"', '\\"')


def main():
    names = [c[0] for c in CASES]
    if len(set(names)) != len(names):
        dup = sorted({n for n in names if names.count(n) > 1})
        sys.stderr.write("用例名重复：%s\n" % (", ".join(dup),))
        sys.exit(3)

    out = []
    out.append("// 由 tools/_gen_mcp_rpc_cases.py 自动生成，请勿手改。")
    out.append("// 期望值来自 Python 真身 source/init.py 的 _on_rpc（AST 逐字抽取 + 桩注入）。")
    out.append("")
    out.append("struct RpcCase {")
    out.append("    const char* name;")
    out.append("    const char* payload_hex;")
    out.append("    const char* uid;")
    out.append("    const char* player_id;")
    out.append("    const char* engine_version;")
    out.append("    const char* patch_version;")
    out.append("    bool        android_uid;")
    out.append("    int         exp_frames;   // -1 = 未识别（NotMine，交回 Python）")
    out.append("    const char* exp0_hex;")
    out.append("    const char* exp1_hex;")
    out.append("    // 真身 `engine.trigger(\"uid2id\", x)` 里 x 的 Python 类型名（\"\" = 本用例不触发 uid2id）。")
    out.append("    // 由真身**真实执行**派生（_EngineStub.trigger 记录的 *args[0]）—— 即 handler 会收到的")
    out.append("    // 第 1 个位置参数类型。C++ 侧据此断言 uid2id 载荷的 MpValue 类型。")
    out.append("    const char* exp_uid2id_type;")
    out.append("};")
    out.append("")
    out.append("static const RpcCase kRpcCases[] = {")

    notes = []
    for (name, payload, uid, player_id, engine_ver, patch_ver) in CASES:
        frames, triggers, raised = run_case(payload, uid, player_id, engine_ver, patch_ver)
        recognized = is_recognized(payload)
        android = int(uid) > 2147483647
        f0 = binascii.hexlify(frames[0]).decode() if len(frames) >= 1 else ""
        f1 = binascii.hexlify(frames[1]).decode() if len(frames) >= 2 else ""
        # 真身 uid2id 实参的 Python 类型名：`_EngineStub.trigger(self, name, *args)` 记录的
        # args[0] —— 即真身交给 handler 的第 1 个位置参数（`engine.trigger("uid2id", resp[1][1])`）。
        # ⚠ 这列是「trigger_event 不得设 list/tuple 类型门」的载荷证据：
        #   c_cmd_map ⇒ dict、c_cmd_scalar ⇒ str，两者都**不是** list/tuple。
        uid2id_type = ""
        for tname, targs in triggers:
            if tname == "uid2id" and targs:
                uid2id_type = type(targs[0]).__name__
                break
        out.append('    { "%s", "%s", "%s", "%s", "%s", "%s", %s, %d, "%s", "%s", "%s" },'
                   % (esc(name),
                      binascii.hexlify(payload).decode(),
                      esc(uid), esc(player_id), esc(engine_ver), esc(patch_ver),
                      "true" if android else "false",
                      len(frames) if recognized else -1, f0, f1, esc(uid2id_type)))
        if len(frames) > 2:
            sys.stderr.write("case %s produced %d frames (>2), 用例表容不下\n" % (name, len(frames)))
            sys.exit(3)
        if raised:
            notes.append("%-32s 真身抛异常：%s" % (name, raised))
        if triggers:
            # 带上实参类型：uid2id(dict) / uid2id(str) 直接暴露「载荷不是 list/tuple」。
            tdesc = ",".join(
                t[0] + ("(" + type(t[1][0]).__name__ + ")" if t[1] else "()")
                for t in triggers)
            notes.append("%-32s 真身触发事件：%s" % (name, tdesc))

    out.append("};")
    out.append("static const size_t kRpcCaseCount = sizeof(kRpcCases) / sizeof(kRpcCases[0]);")
    out.append("")
    out.append("// Python 真身在这些用例上抛异常 / 发事件（仅作记录，不参与字节比对）：")
    for n in notes:
        out.append("//   " + n)
    sys.stdout.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
