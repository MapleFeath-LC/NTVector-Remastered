#!/usr/bin/env bash
# 编译并运行 tools/priority_order_test.cpp（本机 MSVC，手工拼 INCLUDE/LIB）。
# 路径拼法与 syntax_check.sh / compress_algo_test.sh 保持一致 —— 不一致会出现
# 「检查器能编、测试编不过」。
# ⚠ 本测试是**纯标准库**实现（无 zlib / 无 Python / 无工程头），因此不需要桩文件。
set -u

ROOT="E:/source_code/Vector_312/Vector"
MSVC="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207"
SDK="C:/Program Files (x86)/Windows Kits/10"
SDKVER="10.0.26100.0"
CL="$MSVC/bin/Hostx64/x64/cl.exe"

export INCLUDE="$MSVC/include;$SDK/Include/$SDKVER/ucrt;$SDK/Include/$SDKVER/shared;$SDK/Include/$SDKVER/um"
export LIB="$MSVC/lib/x64;$SDK/Lib/$SDKVER/ucrt/x64;$SDK/Lib/$SDKVER/um/x64"

export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ 必须 TMPDIR=/tmp 强制 POSIX 形式路径（safe-delete 钩子拒收带盘符的删除）。
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_priority_order_report.txt"

{
  echo "=== 编译 ==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 \
    /Fe:"$TMPW\\priority_order_test.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/priority_order_test.cpp" 2>&1
  rc=$?
  echo "=== 编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    echo "=== 运行 ==="
    "$TMPW\\priority_order_test.exe" 2>&1
    echo "=== 运行退出码=$? ==="
  fi
} > "$OUT" 2>&1

# 收尾：逐个删文件 + rmdir，不用 rm -rf（带盘符路径会被钩子拦下）。
rm -f "$TMPD"/*.obj "$TMPD"/*.exe "$TMPD"/*.pdb 2>/dev/null
rmdir "$TMPD" 2>/dev/null

cat "$OUT"
grep -q "=== 运行退出码=0 ===" "$OUT" && exit 0
exit 1
