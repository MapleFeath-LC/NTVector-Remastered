# -*- coding: utf-8 -*-
"""生成 RC4 参考向量（对照实验的期望值来源）。

真身：Launcher/Vector-Android-Launcher/source/RC4.py（部署到 site-packages 的那份）。
本脚本**直接 import 真身**（同源、不拷贝、不重写），打印出可直接粘进
tools/rc4_equiv_check.cpp 的期望值，杜绝手写期望值。

用法：python tools/_gen_rc4_vectors.py
"""
import binascii
import importlib.util
import os
import sys

_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# 真身可能与本工程同级（E:/source_code/Vector_312/{Vector,Launcher}），也可能被拷进
# 工程内（Vector/Launcher/...）。两处都试，取第一个存在的。
_CANDIDATES = [
    os.path.join(_ROOT, "..", "Launcher", "Vector-Android-Launcher", "source", "RC4.py"),
    os.path.join(_ROOT, "Launcher", "Vector-Android-Launcher", "source", "RC4.py"),
    os.path.join(_ROOT, "..", "..", "Launcher", "Vector-Android-Launcher", "source", "RC4.py"),
]
_RC4_PY = next((os.path.normpath(p) for p in _CANDIDATES if os.path.exists(p)), None)

if _RC4_PY is None:
    print("reference not found; tried:")
    for p in _CANDIDATES:
        print("  " + os.path.normpath(p))
    sys.exit(2)

_spec = importlib.util.spec_from_file_location("_ref_rc4", _RC4_PY)
ref = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ref)

# 真身 init.py 里实际用的那个 key（binascii.unhexlify("8D06E8C8B7D7B7284651AE04")）
REAL_KEY = binascii.unhexlify("8D06E8C8B7D7B7284651AE04")

cases = [
    ("real-key / 空数据", REAL_KEY, b""),
    ("real-key / 单字节", REAL_KEY, b"\x00"),
    ("real-key / 64B 序列", REAL_KEY, bytes(range(64))),
    ("real-key / 全 0xFF 32B", REAL_KEY, b"\xff" * 32),
    ("空 key（Python 抛 ValueError）", b"", b"\x01\x02"),
    ("单字节 key", b"\x9c", bytes(range(256))),
    ("31 字节 key", bytes(range(31)), b"\xde\xad\xbe\xef" * 40),
    ("256 字节 key", bytes(range(256)), b"\x5a" * 300),
    ("长数据 1000B", REAL_KEY, bytes((i * 7 + 3) & 0xFF for i in range(1000))),
]

print("// ---- 由 tools/_gen_rc4_vectors.py 生成，请勿手改 ----")
print("struct Rc4Vector { const char* name; const char* key_hex; const char* data_hex; const char* want_hex; };")
print("static const Rc4Vector kRc4Vectors[] = {")
for name, key, data in cases:
    try:
        got = ref.rc4(key, data)
        want = binascii.hexlify(got).decode("ascii")
    except ValueError:
        want = ""   # 空 key：C++ 侧约定返回空串
    print('    { "%s", "%s", "%s", "%s" },' % (
        name, binascii.hexlify(key).decode("ascii"),
        binascii.hexlify(data).decode("ascii"), want))
print("};")
print("static const int kRc4VectorCount = %d;" % len(cases))
