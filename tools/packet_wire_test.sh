#!/usr/bin/env bash
# 编译并运行 tools/packet_wire_test.cpp（本机 MSVC，手工拼 INCLUDE/LIB）。
# 路径拼法与 syntax_check.sh 保持一致 —— 两者不一致会出现「检查器能编、测试编不过」。
set -u

ROOT="E:/source_code/Vector_312/Vector"
APP="$ROOT/application"
MSVC="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207"
SDK="C:/Program Files (x86)/Windows Kits/10"
SDKVER="10.0.26100.0"
PYINC="C:/Users/Admin/AppData/Local/Programs/Python/Python312/include"
CL="$MSVC/bin/Hostx64/x64/cl.exe"

export INCLUDE="$APP;$APP/include/include;$APP/include/SLikeNet-master/Source;$APP/include/openssl_3.5.1;$APP/include/zlib-1.3.1;$APP/include/websockets;$APP/include/pybind11;$APP/include/libdatachannel;$PYINC;$MSVC/include;$SDK/Include/$SDKVER/ucrt;$SDK/Include/$SDKVER/shared;$SDK/Include/$SDKVER/um;$SDK/Include/$SDKVER/winrt"

# 链接阶段要的运行时库（libcpmt.lib 等）在 MSVC/lib/x64，系统库在 SDK 的 Lib 下。
# 少了 LIB 会报 LNK1104: 无法打开文件“libcpmt.lib”。
export LIB="$MSVC/lib/x64;$SDK/Lib/$SDKVER/ucrt/x64;$SDK/Lib/$SDKVER/um/x64"

# ⚠ Git Bash 会把 / 开头的参数当路径转换，必须关掉（详见 syntax_check.sh 的说明）。
export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ 必须 TMPDIR=/tmp 强制 POSIX 形式路径：本机 TMP/TEMP 是 Windows 形式
#   (C:\Users\...\Temp\xxx)，而本环境的 safe-delete 钩子会以
#   [SAFE_DELETE_INVALID_PATH] embedded drive prefix is not allowed 拒绝
#   任何带盘符前缀的删除 —— 于是收尾的 rm -rf 失败，测试脚本永远在最后一步断掉。
#   （cygpath -w 仍然给编译器一个 Windows 路径，两件事互不影响。）
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_wire_test_report.txt"

"$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 \
  /Fe:"$TMPW\\wire_test.exe" /Fo:"$TMPW\\" \
  "$ROOT/tools/packet_wire_test.cpp" \
  "$APP/Packets/PacketBase.cpp" \
  "$APP/Packets/ChangeDimension.cpp" \
  "$APP/Packets/Respawn.cpp" \
  "$APP/Packets/ServerboundLoadingScreen.cpp" \
  "$APP/Packets/Disconnect.cpp" \
  "$APP/Crypto/BinaryWriter.cpp" \
  "$APP/Crypto/BinaryReader.cpp" > "$OUT" 2>&1
rc=$?
if [ $rc -ne 0 ]; then
  echo "--- 编译失败（rc=$rc）" >> "$OUT"
  rm -rf "$TMPD"
  exit 1
fi

"$TMPW\\wire_test.exe" >> "$OUT" 2>&1
rc=$?
rm -rf "$TMPD"
exit $rc
