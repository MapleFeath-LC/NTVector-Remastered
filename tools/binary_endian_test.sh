#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# 编译并运行 tools/binary_endian_test.cpp（第 82 轮：定长标量层字节级对照实验）。
#
# 路径拼法与 tools/packet_wire_test.sh 保持一致 —— 两者不一致会出现
# 「守门器能编、测试编不过」的假结论。
#
# 用法：bash tools/binary_endian_test.sh
# 退出码：0 = 全部通过；非 0 = 有断言失败（明细见 tools/_binary_endian_report.txt）
# ---------------------------------------------------------------------------
set -u

ROOT="E:/source_code/Vector_312/Vector"
APP="$ROOT/application"
MSVC="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207"
SDK="C:/Program Files (x86)/Windows Kits/10"
SDKVER="10.0.26100.0"
PYINC="C:/Users/Admin/AppData/Local/Programs/Python/Python312/include"
CL="$MSVC/bin/Hostx64/x64/cl.exe"

export INCLUDE="$APP;$APP/include/include;$APP/include/SLikeNet-master/Source;$APP/include/openssl_3.5.1;$APP/include/zlib-1.3.1;$APP/include/websockets;$APP/include/pybind11;$APP/include/libdatachannel;$PYINC;$MSVC/include;$SDK/Include/$SDKVER/ucrt;$SDK/Include/$SDKVER/shared;$SDK/Include/$SDKVER/um;$SDK/Include/$SDKVER/winrt"
export LIB="$MSVC/lib/x64;$SDK/Lib/$SDKVER/ucrt/x64;$SDK/Lib/$SDKVER/um/x64"

# ⚠ Git Bash 会把 / 开头的参数当路径转换，必须关掉
export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ TMPDIR=/tmp 强制 POSIX 形式：本机 TMP/TEMP 是 Windows 形式（带盘符前缀），
#   会被 safe-delete 钩子拒绝，导致收尾 rm -rf 失败。
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_binary_endian_report.txt"

{
  echo "=== 编译 ==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 \
    /Fe:"$TMPW\\bin_endian_test.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/binary_endian_test.cpp" \
    "$APP/Crypto/BinaryWriter.cpp" \
    "$APP/Crypto/BinaryReader.cpp" \
    && echo "BUILD OK" || echo "BUILD FAILED"
} > "$OUT" 2>&1

if grep -q "BUILD FAILED" "$OUT"; then
  echo "编译失败，详见 $OUT"
  rm -rf "$TMPD"
  exit 1
fi

# ---- 运行正例 ----
echo "" >> "$OUT"
echo "=== 运行 ===" >> "$OUT"
"$TMPD/bin_endian_test.exe" >> "$OUT" 2>&1
RC=$?
rm -rf "$TMPD"

# 报告一律落盘再读：终端输出遇非 ASCII（源码里的中文诊断）会乱码
cat "$OUT"

echo ""
echo "退出码 = $RC"
exit $RC
