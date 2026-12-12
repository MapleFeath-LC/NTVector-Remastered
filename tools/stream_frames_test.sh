#!/usr/bin/env bash
# 编译并运行 tools/stream_frames_test.cpp（本机 MSVC，手工拼 INCLUDE/LIB）。
# 路径拼法与 syntax_check.sh / inflate_bomb_test.sh 保持一致 —— 不一致会出现
# 「检查器能编、测试编不过」。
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

# ⚠ Git Bash 会把 / 开头的参数当路径转换，必须关掉（详见 syntax_check.sh 的说明）。
export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ 必须 TMPDIR=/tmp 强制 POSIX 形式路径：本机 TMP/TEMP 是 Windows 形式，
#   safe-delete 钩子会以 [SAFE_DELETE_INVALID_PATH] 拒绝任何带盘符前缀的删除。
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_stream_frames_report.txt"

# zlib 在工程里是**源码编入**的（application/CMakeLists.txt 链接目标 zlibstatic）。
# 直接编译 zlib 的核心 .c（文件清单与 inflate_bomb_test.sh 一致）。
ZDIR="$APP/include/zlib-1.3.1"
ZSRCS=("$ZDIR/adler32.c" "$ZDIR/crc32.c" "$ZDIR/inflate.c" "$ZDIR/inftrees.c"
       "$ZDIR/inffast.c" "$ZDIR/deflate.c" "$ZDIR/trees.c" "$ZDIR/zutil.c")

# ---- 测试桩：只提供 LOG 宏需要的外部符号，避免拉进整个生产 Logger ----------
# ⚠ 必须与 inflate_bomb_test.sh 同源（只允许改一处源码，其余只扫描报告）。
cat > "$TMPD/_stubs.cpp" <<'EOF'
#include "Core/StartupParams.h"
#include "Core/Logger.h"
#include <cstddef>

bool Params::logger = false;

Logger& Logger::getInstance() {
    static alignas(Logger) unsigned char storage[sizeof(Logger)];
    return *reinterpret_cast<Logger*>(storage);
}
EOF
STUBW="$TMPW\\_stubs.cpp"

# ⚠ 被测对象是工程**真实实现** $APP/Crypto/ZlibStreamCompressor.cpp，
#   直接编进来（不复制粘贴源码），保证测的是线上那份代码。
IMPL="$APP/Crypto/ZlibStreamCompressor.cpp"

{
  echo "=== 编译（正版：工程持久流实现）==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 /wd4267 /wd4244 \
    /DFP_STATIC /DNO_GZCOMPRESS \
    /Fe:"$TMPW\\stream_frames_test.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/stream_frames_test.cpp" "$IMPL" "$STUBW" "${ZSRCS[@]}" 2>&1
  rc=$?
  echo "=== 编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    echo "=== 运行（正版）==="
    "$TMPW\\stream_frames_test.exe" 2>&1
    echo "=== 运行退出码=$? ==="
  fi
} > "$OUT" 2>&1

# ---- 阳性对照：-DNO_PERSISTENT_STREAM 把被测实现换成「每帧 reset」退化版 ----
# 退化版下 [4]（跨帧拼接==原消息）必然 FAIL ⇒ 整体 rc≠0。
# 若退化版仍 rc=0，说明 [4] 恒真、根本没在检验持久流 —— 此时本脚本应判失败。
{
  echo ""
  echo "=== 阳性对照：-DNO_PERSISTENT_STREAM（撤掉持久流支持）==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 /wd4267 /wd4244 \
    /DFP_STATIC /DNO_GZCOMPRESS /DNO_PERSISTENT_STREAM \
    /Fe:"$TMPW\\stream_frames_neg.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/stream_frames_test.cpp" "$STUBW" "${ZSRCS[@]}" 2>&1
  rc=$?
  echo "=== 阳性对照编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    "$TMPW\\stream_frames_neg.exe" > "$TMPD/_neg.txt" 2>&1
    negrc=$?
    cat "$TMPD/_neg.txt"
    echo "=== 阳性对照运行退出码=$negrc（期望 != 0）==="
  fi
} >> "$OUT" 2>&1

# 收尾：逐个删文件 + rmdir，不用 rm -rf（带盘符路径会被钩子拦下）。
rm -f "$TMPD/_stubs.cpp" "$TMPD/_neg.txt" "$TMPD"/*.obj "$TMPD"/*.exe "$TMPD"/*.pdb 2>/dev/null
rmdir "$TMPD" 2>/dev/null

cat "$OUT"
# 判定：正版必须 0；阳性对照必须出现「期望 != 0」且其后不是 0。
grep -q "=== 运行退出码=0 ===" "$OUT" || exit 1
grep -q "=== 阳性对照运行退出码=0（期望 != 0）===" "$OUT" && exit 1
grep -q "=== 阳性对照运行退出码=" "$OUT" || exit 1
exit 0
