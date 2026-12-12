# -*- coding: utf-8 -*-
"""生成 msgpack 兼容性对照实验的用例表（期望值来源）。

真身：Launcher/Vector-Android-Launcher/source/umsgpack.py
本脚本**直接 import 真身**，用它 packb() 出期望字节，并把同一个对象翻译成
构造 MpValue 的 C++ 代码 —— 期望值与用例都由真身派生，杜绝手写。

输出：tools/_msgpack_cases.inc

用法：python tools/_gen_msgpack_cases.py
"""
import binascii
import importlib.util
import os
import sys

_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_CANDIDATES = [
    os.path.join(_ROOT, "..", "Launcher", "Vector-Android-Launcher", "source", "umsgpack.py"),
    os.path.join(_ROOT, "Launcher", "Vector-Android-Launcher", "source", "umsgpack.py"),
    os.path.join(_ROOT, "..", "..", "Launcher", "Vector-Android-Launcher", "source", "umsgpack.py"),
]
_UMP = next((os.path.normpath(p) for p in _CANDIDATES if os.path.exists(p)), None)
if _UMP is None:
    print("reference not found; tried:")
    for p in _CANDIDATES:
        print("  " + os.path.normpath(p))
    sys.exit(2)

_spec = importlib.util.spec_from_file_location("_ref_umsgpack", _UMP)
ref = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ref)

assert ref.compatibility is True, "真身必须处于 compatibility=True（raw 编码）模式"

_uid = "1234567890"                 # 占位 uid
_VALM = "0123456789abcdef0123456789abcdef"   # 32 字节（raw16 边界）
_SIGN = "fedcba9876543210fedcba9876543210"
_GAME = "aabbccddeeff00112233445566778899"
_TAIL = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"  # 64 字节

# 覆盖四条 RPC 响应 + 编码边界。顺序 = 输出顺序。
CASES = [
    ("str 空", ""),
    ("str 31B(fixraw 上界)", "A" * 31),
    ("str 32B(raw16 下界/str8 陷阱)", "B" * 32),
    ("str 255B", "C" * 255),
    ("str 256B", "D" * 256),
    ("str UTF-8 中文", "中文测试 abc"),

    ("nil", None),
    ("bool true", True),
    ("bool false", False),

    ("int 0", 0),
    ("int 127", 127),
    ("int 128", 128),
    ("int 255", 255),
    ("int 256", 256),
    ("int 65535", 65535),
    ("int 65536", 65536),
    ("int 4294967295", 4294967295),
    ("int 4294967296", 4294967296),
    ("int -1", -1),
    ("int -32", -32),
    ("int -33", -33),
    ("int -128", -128),
    ("int -129", -129),
    ("int -32769", -32769),

    ("bin 3B", bytearray(b"\x00\x01\x02")),

    ("array 空", []),
    ("array 16 元素", list(range(16))),
    ("map 空", {}),
    ("map 保序 3 键", {"z": 1, "a": 2, "m": 3}),

    # ---- 四条 RPC 响应真身形态 ----
    ("RPC ClientLoadAddonsFinishedFromGac", ["ClientLoadAddonsFinishedFromGac", [], None]),
    ("RPC C2SHeartBeat", ["C2SHeartBeat",
                          [{"is_64": False, "t": 1748429465, "is_android": False}], None]),
    ("RPC e", ["e", [], None]),
    ("RPC SyncUsingMod", ["SyncUsingMod",
                          [[], "c18e65aa-7b21-4637-9b63-8ad63622ef01", None, False, {}], None]),
    ("RPC SetStartType(64B hex)", ["SetStartType", [_TAIL], None]),
    ("RPC SetMCPCheckNum", ["SetMCPCheckNum",
                            [[_VALM, _SIGN], False, [], "", "", 3, _GAME], None]),
]

_lines = []
_ctr = [0]


def emit(obj, out):
    """把 Python 对象翻译成构造 MpValue 的 C++ 表达式（用临时变量表达嵌套）。"""
    if obj is None:
        return "MpValue::make_nil()"
    if obj is True:
        return "MpValue::make_bool(true)"
    if obj is False:
        return "MpValue::make_bool(false)"
    if isinstance(obj, int):
        return "MpValue::make_int((int64_t)%d)" % obj
    if isinstance(obj, float):
        return "MpValue::make_double(%r)" % obj
    if isinstance(obj, str):
        return "MpValue::make_str(hx(\"%s\"))" % binascii.hexlify(obj.encode("utf-8")).decode("ascii")
    if isinstance(obj, (bytes, bytearray)):
        return "MpValue::make_bin(hx(\"%s\"))" % binascii.hexlify(bytes(obj)).decode("ascii")
    if isinstance(obj, (list, tuple)):
        idx = _ctr[0]
        _ctr[0] += 1
        var = "a%d" % idx
        out.append("    MpValue %s = MpValue::make_array();" % var)
        for item in obj:
            out.append("    %s.push(%s);" % (var, emit(item, out)))
        return var
    if isinstance(obj, dict):
        idx = _ctr[0]
        _ctr[0] += 1
        var = "m%d" % idx
        out.append("    MpValue %s = MpValue::make_map();" % var)
        for k, v in obj.items():
            out.append("    %s.set(%s, %s);" % (var, emit(k, out), emit(v, out)))
        return var
    raise TypeError("unsupported: %r" % (obj,))


_lines = []
_builders = []
for i, (name, obj) in enumerate(CASES):
    body = []
    tail = emit(obj, body)
    _builders.append("mp_case_%d" % i)
    _lines.append("static MpValue mp_case_%d() {" % i)
    _lines.extend(body)
    _lines.append("    return %s;" % tail)
    _lines.append("}")

print("// ---- 由 tools/_gen_msgpack_cases.py 生成，请勿手改 ----")
print("// 真身：Launcher/Vector-Android-Launcher/source/umsgpack.py (compatibility=True)")
print("")
for ln in _lines:
    print(ln)
print("")
print("struct MpCase { const char* name; MpValue (*build)(); const char* want_hex; };")
print("static const MpCase kMpCases[] = {")
for i, (name, obj) in enumerate(CASES):
    packed = binascii.hexlify(ref.packb(obj)).decode("ascii")
    print('    { "%s", mp_case_%d, "%s" },' % (
        name.replace('"', "'"), i, packed))
print("};")
print("static const int kMpCaseCount = %d;" % len(CASES))
