#!/usr/bin/env bash
# EasyUtils 三处加固（encrypt offset / base64url 下标回绕 / ComputeDynamicToken 长度）
# 的「修复前 vs 修复后」动态对照实验入口。
#
# 判定：
#   new                    → rc=0 且无 [FAIL]（修复后行为正确）
#   old-encrypt            → rc!=0 或含 AddressSanitizer（修复前 offset=5 越界读）
#   old-b64                → rc!=0 或含 AddressSanitizer（修复前 32 个 '=' 下标回绕）
#   old-token              → rc!=0 或含 AddressSanitizer（修复前固定读 16 字节 ⇒
#                            越过 std::string 的 size()，MSVC ASAN 报 container-overflow）
# 四项全中才 PASS。
#
# 用法：bash tools/easyutils_guard_test.sh
#
# 环境注意（本机）：
#   - vcvars64.bat 的 reg.exe 被安全策略拦，故手工拼 INCLUDE/LIB
#   - /utf-8 必需（源码含中文注释）
#   - INCLUDE 用 cygpath -m（E:/... 形式）：既被 cl 接受，也不触发 MSYS 的路径改写
#   - MSVC ASAN 需要 clang_rt.asan_dynamic-x86_64.dll 在 PATH 上

set -u
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL="*"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
APP="$ROOT/application"
DRIVER="$HERE/easyutils_guard_test.cpp"

OUT_DIR="${TMPDIR:-/tmp}/easyutils_guard_$$"
mkdir -p "$OUT_DIR"

VCROOT=""
for c in "/c/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC" \
         "/c/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/MSVC" \
         "/c/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/MSVC" \
         "/c/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC"; do
    [ -d "$c" ] && { VCROOT="$c"; break; }
done
if [ -z "$VCROOT" ]; then
    echo "[SKIP] 未找到 MSVC 工具链（Linux 下可用 clang -fsanitize=address 复现）"
    exit 0
fi
VER="$(ls "$VCROOT" | sort -V | tail -1)"
VCDIR="$VCROOT/$VER"
CL="$VCDIR/bin/Hostx64/x64/cl.exe"
[ -f "$CL" ] || { echo "[SKIP] 无 cl.exe: $CL"; exit 0; }

SDKINC=""
for c in "/c/Program Files (x86)/Windows Kits/10/Include" "/c/Program Files/Windows Kits/10/Include"; do
    [ -d "$c" ] && { SDKINC="$c"; break; }
done
[ -n "$SDKINC" ] || { echo "[SKIP] 未找到 Windows SDK"; exit 0; }
SDKVER="$(ls "$SDKINC" | sort -V | tail -1)"
SDKLIB=""
for c in "/c/Program Files (x86)/Windows Kits/10/Lib/$SDKVER" "/c/Program Files/Windows Kits/10/Lib/$SDKVER"; do
    [ -d "$c" ] && { SDKLIB="$c"; break; }
done
[ -n "$SDKLIB" ] || { echo "[SKIP] 未找到 SDK Lib"; exit 0; }

M_APP="$(cygpath -m "$APP")"
M_VC="$(cygpath -m "$VCDIR")"
M_SDKINC="$(cygpath -m "$SDKINC/$SDKVER")"
M_SDKLIB="$(cygpath -m "$SDKLIB")"
export INCLUDE="$M_APP;$M_APP/Crypto;$M_APP/include/openssl_3.5.1;$M_APP/include/SLikeNet-master/Source;$M_APP/include/SLikeNet-master/Source/include;$M_VC/include;$M_SDKINC/ucrt;$M_SDKINC/um;$M_SDKINC/shared"
export LIB="$M_VC/lib/x64;$M_SDKLIB/ucrt/x64;$M_SDKLIB/um/x64"
export PATH="$VCDIR/bin/Hostx64/x64:$PATH"

LOG="$OUT_DIR/build.log"
echo "=== 编译 ==="
( cd "$OUT_DIR" && "$CL" -nologo -std:c++17 -EHsc -O1 -utf-8 -Zi -fsanitize=address \
    -D_CRT_SECURE_NO_WARNINGS -DWIN32 -DNDEBUG \
    "$(cygpath -m "$DRIVER")" -Fe:"$(cygpath -m "$OUT_DIR/easyutils_guard_test.exe")" ) >"$LOG" 2>&1
rc=$?
if [ $rc -ne 0 ]; then
    echo "编译失败 rc=$rc；日志：$LOG"
    iconv -f GBK -t UTF-8 "$LOG" 2>/dev/null | tail -30 || tail -30 "$LOG"
    exit 1
fi

EXE="$OUT_DIR/easyutils_guard_test.exe"
[ -f "$EXE" ] || { echo "未生成可执行文件"; exit 2; }

verdict=0

echo
echo "=== [1/4] new：修复后行为 ==="
"$EXE" new > "$OUT_DIR/new.out" 2>&1
rc_new=$?
cat "$OUT_DIR/new.out"
echo "rc=$rc_new"
if [ $rc_new -ne 0 ] || grep -q "\[FAIL\]" "$OUT_DIR/new.out"; then
    echo ">>> new 未通过"; verdict=1
fi

for m in old-encrypt old-b64 old-token; do
    echo
    echo "=== $m：修复前形态必须越界 ==="
    "$EXE" "$m" > "$OUT_DIR/$m.out" 2>&1
    rc_o=$?
    head -12 "$OUT_DIR/$m.out"
    echo "rc=$rc_o"
    if [ $rc_o -ne 0 ] || grep -q "AddressSanitizer" "$OUT_DIR/$m.out"; then
        echo ">>> $m 符合预期（越界/崩溃）"
    else
        echo ">>> $m 未触发越界 —— 实验无效"; verdict=1
    fi
done

echo
if [ $verdict -eq 0 ]; then
    echo ">>> 结论：PASS —— 三处加固的「修复前有缺陷 / 修复后正确」均已动态坐实。"
else
    echo ">>> 结论：FAIL（见上）"
fi
find "$OUT_DIR" -maxdepth 1 -type f -delete 2>/dev/null
exit $verdict
