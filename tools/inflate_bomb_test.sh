#!/usr/bin/env bash
# 编译并运行 tools/inflate_bomb_test.cpp（本机 MSVC，手工拼 INCLUDE/LIB）。
# 路径拼法与 syntax_check.sh / packet_wire_test.sh 保持一致 —— 不一致会出现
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
OUT="$ROOT/tools/_inflate_bomb_report.txt"

# zlib 在工程里是**源码编入**的（application/CMakeLists.txt 链接目标 zlibstatic，
# 由 include/zlib-1.3.1 子目录构建），没有预编译 .lib 可取。
# 因此直接编译 zlib 的核心 .c。所需文件由链接错误逐条逼出（不要凭印象少给）：
#   inflate / inflate_table → inflate.c / inftrees.c（inffast.c 被 inflate.c include）
#   deflate* / deflateBound  → deflate.c
#   _tr_init/_tr_flush_block/_length_code/_dist_code → trees.c
#   z_errmsg 等              → zutil.c
#   adler32/crc32            → adler32.c / crc32.c
ZDIR="$APP/include/zlib-1.3.1"
ZSRCS=("$ZDIR/adler32.c" "$ZDIR/crc32.c" "$ZDIR/inflate.c" "$ZDIR/inftrees.c"
       "$ZDIR/inffast.c" "$ZDIR/deflate.c" "$ZDIR/trees.c" "$ZDIR/zutil.c")

# ---- 测试桩：只提供 LOG 宏需要的外部符号，避免拉进整个生产 Logger ----------
# ⚠ Logger 的构造/析构是 private（单例），不能在栈上或匿名命名空间里直接定义实体。
#   这里用「裸内存 + placement 不构造」的极小桩：isEnabled()/log() 都是头内实现，
#   本测试从不开启日志类别（Params::logger = false 让 LOG 宏第一层就短路），
#   因此返回的对象只要**地址稳定**即可 —— 与工程「单例刻意不析构」的既有约定同路数。
cat > "$TMPD/_stubs.cpp" <<'EOF'
#include "Core/StartupParams.h"
#include "Core/Logger.h"
#include <cstddef>

bool Params::logger = false;

Logger& Logger::getInstance() {
    // 对齐足够的原始存储，不做构造（本测试不触达任何需要构造成员的路径）。
    static alignas(Logger) unsigned char storage[sizeof(Logger)];
    return *reinterpret_cast<Logger*>(storage);
}
EOF
# ⚠ 传给 cl 的路径必须是 Windows 形式：MSYS 会把 `/tmp/...` 当成命令行选项，
#   报 D9002「忽略未知选项」，该文件于是根本没进编译 → 上面两个桩符号变 LNK2019。
STUBW="$TMPW\\_stubs.cpp"

{
  echo "=== 编译 ==="
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 /wd4267 /wd4244 \
    /DFP_STATIC /DNO_GZCOMPRESS \
    /Fe:"$TMPW\\inflate_bomb_test.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/inflate_bomb_test.cpp" "$STUBW" "${ZSRCS[@]}" 2>&1
  rc=$?
  echo "=== 编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    echo "=== 运行 ==="
    "$TMPW\\inflate_bomb_test.exe" 2>&1
    echo "=== 运行退出码=$? ==="
  fi
} > "$OUT" 2>&1

# 收尾：逐个删文件 + rmdir，不用 rm -rf（带盘符路径会被钩子拦下）。
rm -f "$TMPD/_stubs.cpp" "$TMPD"/*.obj "$TMPD"/*.exe "$TMPD"/*.pdb 2>/dev/null
rmdir "$TMPD" 2>/dev/null

cat "$OUT"
grep -q "=== 运行退出码=0 ===" "$OUT" && exit 0
exit 1
