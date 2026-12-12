#!/usr/bin/env bash
# 编译并运行 tools/event_pool_bench.cpp（第 79 轮新增）。
#
# EventWorkerPool 提交路径对照基准：A = 逐次 submit（改造前行为），
# B = 一次 submitBatch（改造后行为），同一驱动双跑，数字直接可比。
#
# 路径拼法与 syntax_check.sh / priority_order_test.sh 保持一致 —— 不一致会出现
# 「检查器能编、基准编不过」。
# ⚠ 本基准是**纯标准库**（只包含工程真身 EventWorkerPool.h + Logger 桩，
#   不碰 Python / zlib / OpenSSL），因此不需要任何额外 .lib（winmm 由源码内
#   `#pragma comment(lib, ...)` 自动链接）。
set -u

ROOT="E:/source_code/Vector_312/Vector"
APP="$ROOT/application"
MSVC="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207"
SDK="C:/Program Files (x86)/Windows Kits/10"
SDKVER="10.0.26100.0"
CL="$MSVC/bin/Hostx64/x64/cl.exe"

export INCLUDE="$APP;$APP/Core;$APP/include/include;$APP/include/SLikeNet-master/Source;$APP/include/openssl_3.5.1;$APP/include/zlib-1.3.1;$MSVC/include;$SDK/Include/$SDKVER/ucrt;$SDK/Include/$SDKVER/shared;$SDK/Include/$SDKVER/um"
export LIB="$MSVC/lib/x64;$SDK/Lib/$SDKVER/ucrt/x64;$SDK/Lib/$SDKVER/um/x64"

export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ 必须 TMPDIR=/tmp 强制 POSIX 形式路径（safe-delete 钩子拒收带盘符的删除）。
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_event_pool_bench_report.txt"

run_rc=1        # 编译失败时保持非零；本变量在 { } 组内赋值，组外可见（不是子 shell）
{
  echo "=== 编译 ==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /O2 /W3 \
    /Fe:"$TMPW\\event_pool_bench.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/event_pool_bench.cpp" 2>&1
  rc=$?
  echo "=== 编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    echo "=== 运行 ==="
    "$TMPW\\event_pool_bench.exe" 2>&1
    run_rc=$?
    echo "=== 运行退出码=$run_rc ==="
  fi
} > "$OUT" 2>&1

# 收尾：逐个删文件 + rmdir，不用 rm -rf（带盘符路径会被钩子拦下）。
rm -f "$TMPD"/*.obj "$TMPD"/*.exe "$TMPD"/*.pdb 2>/dev/null
rmdir "$TMPD" 2>/dev/null

cat "$OUT"
# ⚠ 判绿只认**运行段真实退出码**（先落变量再 exit）。
#   不用 `grep FAIL` 之类的文本判据：报告里可能带「FAIL = 0」这类字样，
#   文本匹配会把它当命中（第 72 轮踩过的坑）。
exit "$run_rc"
