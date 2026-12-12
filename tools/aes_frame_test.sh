#!/usr/bin/env bash
# 编译并运行 tools/aes_frame_test.cpp（本机 MSVC，手工拼 INCLUDE/LIB）。
# 路径拼法与 syntax_check.sh / stream_frames_test.sh 保持一致。
#
# 被测 = 工程**真实实现** application/Crypto/AES_CTR.cpp（直接编进来，不复制粘贴）。
# 参考 = 本文件内独立书写的 Go 契约模型（SHA256 范围 + CTR XOR），与被测零共享。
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

# ⚠ Git Bash 会把 / 开头的参数当路径转换，必须关掉。
export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ 必须 TMPDIR=/tmp 强制 POSIX 形式路径（safe-delete 钩子拒绝带盘符的删除）。
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_aes_frame_report.txt"

# OpenSSL 在工程里是**静态库**：application/libcrypto_static.lib（CMake 定义 OPENSSL_STATIC）。
# 本实验直接链它，避免运行期 DLL 依赖。
LIBCRYPTO=""
for cand in "$APP/libcrypto_static.lib" "$APP/libcrypto.lib"; do
  [ -f "$cand" ] && LIBCRYPTO="$cand" && break
done

# 被测真身
IMPL="$APP/Crypto/AES_CTR.cpp"

{
  echo "=== 编译（工程真实 AES_CTR + 独立参考模型）==="
  echo "libcrypto: ${LIBCRYPTO:-<未找到>}"
  LIBS=(ws2_32.lib crypt32.lib advapi32.lib user32.lib)
  [ -n "$LIBCRYPTO" ] && LIBS=("$LIBCRYPTO" "${LIBS[@]}")
  "$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 /wd4267 /wd4244 \
    /DFP_STATIC /DOPENSSL_STATIC \
    /Fe:"$TMPW\\aes_frame_test.exe" /Fo:"$TMPW\\" \
    "$ROOT/tools/aes_frame_test.cpp" "$IMPL" "${LIBS[@]}" 2>&1
  rc=$?
  echo "=== 编译退出码=$rc ==="
  if [ $rc -eq 0 ]; then
    echo "=== 运行（正版）==="
    "$TMPW\\aes_frame_test.exe" 2>&1
    echo "=== 运行退出码=$? ==="
  fi
} > "$OUT" 2>&1

# 收尾：逐个删文件 + rmdir，不用 rm -rf。
rm -f "$TMPD"/*.obj "$TMPD"/*.exe "$TMPD"/*.pdb 2>/dev/null
rmdir "$TMPD" 2>/dev/null

cat "$OUT"
# 判定：正版必须 0（且必须真跑出「结果：N 通过 / 0 失败」）。
grep -q "=== 运行退出码=0 ===" "$OUT" || exit 1
grep -q "失败 ===" "$OUT" || exit 1
grep -q "/ 0 失败 ===" "$OUT" || exit 1
exit 0
