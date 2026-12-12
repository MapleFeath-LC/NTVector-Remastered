#!/usr/bin/env bash
# 编译并运行 tools/raw_text_test.cpp（本机 MSVC，手工拼 INCLUDE/LIB + 链 jsoncpp）。
# 路径拼法与 syntax_check.sh / priority_order_test.sh 保持一致。
# ⚠ 本测试**依赖 jsoncpp**（被测实现用 Json::Value），故必须链
#   application/jsoncpp_static.lib —— 该库是 MSVC 格式，MinGW/g++ 链不上
#   （会报一堆 `undefined reference to Json::Value::*`），只能走 MSVC。
set -u

ROOT="E:/source_code/Vector_312/Vector"
MSVC="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207"
SDK="C:/Program Files (x86)/Windows Kits/10"
SDKVER="10.0.26100.0"
CL="$MSVC/bin/Hostx64/x64/cl.exe"

export INCLUDE="$MSVC/include;$SDK/Include/$SDKVER/ucrt;$SDK/Include/$SDKVER/shared;$SDK/Include/$SDKVER/um;$ROOT/application;$ROOT/application/include/include"
export LIB="$MSVC/lib/x64;$SDK/Lib/$SDKVER/ucrt/x64;$SDK/Lib/$SDKVER/um/x64"

export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_raw_text_report.txt"

{
  echo "=== 编译 ==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /MD \
    /Fe:"$TMPW\\raw_text_test.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/raw_text_test.cpp" \
    "$ROOT/application/jsoncpp_static.lib" 2>&1
  rc=$?
  echo "=== 编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    echo "=== 运行 ==="
    "$TMPW\\raw_text_test.exe" 2>&1
    echo "=== 运行退出码=$? ==="
  fi
} > "$OUT" 2>&1

rm -f "$TMPD"/*.obj "$TMPD"/*.exe "$TMPD"/*.pdb 2>/dev/null
rmdir "$TMPD" 2>/dev/null

cat "$OUT"
grep -q "=== 运行退出码=0 ===" "$OUT" && exit 0
exit 1
