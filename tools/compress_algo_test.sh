#!/usr/bin/env bash
# 编译并运行 tools/compress_algo_test.cpp（本机 MSVC，手工拼 INCLUDE/LIB）。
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

export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ 必须 TMPDIR=/tmp 强制 POSIX 形式路径（safe-delete 钩子拒收带盘符的删除）。
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_compress_algo_report.txt"

# 本测试只用到 SnappyCompress / NoneCompress（纯 header 实现，无 zlib 调用），
# 但 PacketCompression.h 间接 include 了 ZlibCompress.h（引入 <zlib.h> 与 LOG 宏）。
# 因此仍需要一个 LOG 桩：只提供 Params::logger 与 Logger::getInstance 的最小定义。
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

# ⚠ 虽然本测试只 new SnappyCompress / NoneCompress，但两者派生自 ZlibCompress，
#   链接期仍需要基类的 zlib 符号（deflate/inflate/deflateBound...）。zlib 在工程里
#   是**源码编入**的，没有预编译 .lib 可取，因此同样编译 zlib 核心 .c。
ZDIR="$APP/include/zlib-1.3.1"
ZSRCS=("$ZDIR/adler32.c" "$ZDIR/crc32.c" "$ZDIR/inflate.c" "$ZDIR/inftrees.c"
       "$ZDIR/inffast.c" "$ZDIR/deflate.c" "$ZDIR/trees.c" "$ZDIR/zutil.c")

{
  echo "=== 编译 ==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 /wd4267 /wd4244 \
    /DFP_STATIC /DNO_GZCOMPRESS \
    /Fe:"$TMPW\\compress_algo_test.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/compress_algo_test.cpp" "$STUBW" "${ZSRCS[@]}" 2>&1
  rc=$?
  echo "=== 编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    echo "=== 运行 ==="
    "$TMPW\\compress_algo_test.exe" 2>&1
    echo "=== 运行退出码=$? ==="
  fi
} > "$OUT" 2>&1

# 收尾：逐个删文件 + rmdir，不用 rm -rf（带盘符路径会被钩子拦下）。
rm -f "$TMPD/_stubs.cpp" "$TMPD"/*.obj "$TMPD"/*.exe "$TMPD"/*.pdb 2>/dev/null
rmdir "$TMPD" 2>/dev/null

cat "$OUT"
grep -q "=== 运行退出码=0 ===" "$OUT" && exit 0
exit 1
