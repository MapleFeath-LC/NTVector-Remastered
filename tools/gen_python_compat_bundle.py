# -*- coding: utf-8 -*-
"""把 python_compat/ 打包成 zip 并生成 C++ 字节数组源文件。

生成的 ``application/Python/python_compat_bundle.cpp`` 会被编译进 exe；
运行时若 exe 目录（或当前目录）没有 python_compat/，就把内嵌 zip 解包到
``plugin_data/cache/python_compat_<指纹>/`` 后再 import。

用法（仓库根目录执行）：
    python tools/gen_python_compat_bundle.py

兼容层任何 .py 变更后都需要重新执行本脚本，否则 exe 里仍是旧快照。
"""

import io
import os
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC_DIR = os.path.join(ROOT, "python_compat")
OUT_CPP = os.path.join(ROOT, "application", "Python", "python_compat_bundle.cpp")
EXCLUDE_DIRS = {"__pycache__"}
EXCLUDE_SUFFIX = (".pyc", ".pyo")


def iter_files():
    items = []
    for dirpath, dirnames, filenames in os.walk(SRC_DIR):
        dirnames[:] = sorted(d for d in dirnames if d not in EXCLUDE_DIRS)
        for name in sorted(filenames):
            if name.endswith(EXCLUDE_SUFFIX):
                continue
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, SRC_DIR).replace(os.sep, "/")
            items.append((rel, full))
    items.sort()
    return items


def build_zip(items):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for rel, full in items:
            info = zipfile.ZipInfo("python_compat/" + rel, (1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            with open(full, "rb") as fp:
                zf.writestr(info, fp.read())
    return buf.getvalue()


def write_cpp(data, count):
    lines = []
    lines.append("// 由 tools/gen_python_compat_bundle.py 自动生成，请勿手改。")
    lines.append("// 内容：python_compat/ 全量源码的 zip（%d 个文件，%d 字节）。" % (count, len(data)))
    lines.append("// 重新生成：python tools/gen_python_compat_bundle.py")
    lines.append("")
    lines.append("#include <cstddef>")
    lines.append("")
    lines.append("extern const unsigned char kPythonCompatZip[] = {")
    for start in range(0, len(data), 16):
        chunk = data[start:start + 16]
        lines.append("    " + "".join("0x%02x, " % b for b in chunk).rstrip())
    lines.append("};")
    lines.append("")
    lines.append("extern const size_t kPythonCompatZipSize = sizeof(kPythonCompatZip);")
    lines.append("")
    with open(OUT_CPP, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines))


def main():
    if not os.path.isdir(SRC_DIR):
        sys.stderr.write("python_compat/ 不存在: %s\n" % SRC_DIR)
        return 1
    items = iter_files()
    if not items:
        sys.stderr.write("python_compat/ 下没有可打包的文件\n")
        return 1
    data = build_zip(items)
    write_cpp(data, len(items))
    sys.stdout.write("已生成 %s\n" % OUT_CPP)
    sys.stdout.write("文件数: %d, zip 大小: %d 字节\n" % (len(items), len(data)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
