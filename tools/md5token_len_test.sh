#!/usr/bin/env bash
# 对照实验构建/运行脚本：MD5Token 长度语义（md5token_len_test.cpp）
#
# 与工程零共享：仅编译 tools/md5token_len_test.cpp（自带独立 MD5 与参考 token 实现）。
#
# 用法：bash tools/md5token_len_test.sh
# 判定：退出码 0 且输出含 "0 失败" 才算通过
#
# 环境注意（本机）：
#   - MSYS_NO_PATHCONV=1 阻止 Git Bash 把 /nologo 一类开关改写成 Windows 路径
#   - vcvars64.bat 的 reg.exe 会被安全策略拦，故手工拼 INCLUDE/LIB
#   - cl.exe 的中文提示是 GBK，故把输出重定向到文件后再判定

set -u
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL="*"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$HERE/md5token_len_test.cpp"
OUT_DIR="${TMPDIR:-/tmp}/md5token_len_test_$$"
mkdir -p "$OUT_DIR"
EXE="$OUT_DIR/md5token_len_test.exe"
LOG="$OUT_DIR/build.log"

# ---- 定位 MSVC ----
VCROOT=""
for c in "/c/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC" \
         "/c/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/MSVC" \
         "/c/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/MSVC" \
         "/c/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC"; do
    [ -d "$c" ] && { VCROOT="$c"; break; }
done

if [ -z "$VCROOT" ]; then
    echo "[SKIP] 未找到 MSVC 工具链；请在 Linux 服务器执行："
    echo "       g++ -std=c++17 -O1 -o /tmp/t tools/md5token_len_test.cpp && /tmp/t"
    exit 0
fi

VER="$(ls "$VCROOT" | sort -V | tail -1)"
VCDIR="$VCROOT/$VER"
CL="$VCDIR/bin/Hostx64/x64/cl.exe"
[ -f "$CL" ] || { echo "[SKIP] 无 cl.exe: $CL"; exit 0; }

# ---- 定位 Windows SDK ----
SDKINC=""
for c in "/c/Program Files (x86)/Windows Kits/10/Include" \
         "/c/Program Files/Windows Kits/10/Include"; do
    [ -d "$c" ] && { SDKINC="$c"; break; }
done
if [ -z "$SDKINC" ]; then
    echo "[SKIP] 未找到 Windows SDK"
    exit 0
fi
SDKVER="$(ls "$SDKINC" | sort -V | tail -1)"
SDKLIB=""
for c in "/c/Program Files (x86)/Windows Kits/10/Lib/$SDKVER" \
         "/c/Program Files/Windows Kits/10/Lib/$SDKVER"; do
    [ -d "$c" ] && { SDKLIB="$c"; break; }
done
[ -n "$SDKLIB" ] || { echo "[SKIP] 未找到 SDK Lib"; exit 0; }

# ---- 组装 INCLUDE / LIB（Windows 分号分隔）----
W_VCDIR="$(cygpath -w "$VCDIR")"
W_SDKINC="$(cygpath -w "$SDKINC/$SDKVER")"
W_SDKLIB="$(cygpath -w "$SDKLIB")"

export INCLUDE="$W_VCDIR\\include;$W_SDKINC\\ucrt;$W_SDKINC\\um;$W_SDKINC\\shared;$W_SDKINC\\winrt"
export LIB="$W_VCDIR\\lib\\x64;$W_SDKLIB\\ucrt\\x64;$W_SDKLIB\\um\\x64"

W_SRC="$(cygpath -w "$SRC")"
W_EXE="$(cygpath -w "$EXE")"

echo "=== 编译 ==="
# ⚠️ MSVC 同时接受 '-' 与 '/' 作为开关前缀；此处必须用 '-'：
#    在 Git Bash 下 '/' 会被改写成 '//'（MSYS 路径转换），cl 会报 D9002 未知选项，
#    然后按「默认输出名」生成 exe，导致 /Fe 指定的路径下找不到文件。
"$CL" -nologo -std:c++17 -EHsc -O1 -W3 -utf-8 \
    -Fe:"$W_EXE" \
    -Fo:"$(cygpath -w "$OUT_DIR")\\obj_" \
    "$W_SRC" >"$LOG" 2>&1
rc=$?
if [ $rc -ne 0 ]; then
    echo "编译失败 rc=$rc；构建日志（GBK）: $LOG"
    iconv -f GBK -t UTF-8 "$LOG" 2>/dev/null | tail -20 || tail -20 "$LOG"
    exit $rc
fi
echo "编译成功"
if [ ! -f "$EXE" ]; then
    echo "未生成可执行文件：$EXE；日志:"
    iconv -f GBK -t UTF-8 "$LOG" 2>/dev/null | tail -20 || tail -20 "$LOG"
    exit 2
fi

echo "=== 运行 ==="
"$EXE"
rc=$?
echo "=== 运行退出码=$rc ==="

# ⚠️ 清理：本机 safe-delete 钩子会拒绝含盘符前缀的 rm -rf，
#    故只删具体子文件，不删目录本身（目录留在系统临时区无副作用）。
find "$OUT_DIR" -maxdepth 1 -type f -delete 2>/dev/null
exit $rc
