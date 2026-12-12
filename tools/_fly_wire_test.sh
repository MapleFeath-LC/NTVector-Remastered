#!/usr/bin/env bash
# 编译并运行 .workbuddy/_vp_fly.cpp（第 60 轮：PlayerAuthInput(144) 线格式取证）。
#
# 目的：把「叠加飞行输入位之后」的出站帧逐字节落到 tools/_fly_wire_report.txt，
# 再交给 .workbuddy/_check_proto.py 按 1.21.120 协议表解码，要求恰好读完、无剩余字节。
#
# 路径拼法与 syntax_check.sh / packet_wire_test.sh 保持一致 —— 三者不一致会出现
# 「检查器能编、测试编不过」这类假故障。
set -u

ROOT="E:/source_code/Vector_312/Vector"
APP="$ROOT/application"
BUD="$ROOT/.workbuddy"
MSVC="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207"
SDK="C:/Program Files (x86)/Windows Kits/10"
SDKVER="10.0.26100.0"
PYINC="C:/Users/Admin/AppData/Local/Programs/Python/Python312/include"
CL="$MSVC/bin/Hostx64/x64/cl.exe"

export INCLUDE="$APP;$APP/include/include;$APP/include/SLikeNet-master/Source;$APP/include/openssl_3.5.1;$APP/include/zlib-1.3.1;$APP/include/websockets;$APP/include/pybind11;$APP/include/libdatachannel;$PYINC;$MSVC/include;$SDK/Include/$SDKVER/ucrt;$SDK/Include/$SDKVER/shared;$SDK/Include/$SDKVER/um;$SDK/Include/$SDKVER/winrt"
export LIB="$MSVC/lib/x64;$SDK/Lib/$SDKVER/ucrt/x64;$SDK/Lib/$SDKVER/um/x64"

export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

# ⚠ TMPDIR=/tmp 强制 POSIX 形式：本机 TMP/TEMP 是 Windows 形式，safe-delete 钩子会以
#   [SAFE_DELETE_INVALID_PATH] embedded drive prefix is not allowed 拒绝带盘符前缀的删除。
TMPD="$(TMPDIR=/tmp mktemp -d)"
TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
OUT="$ROOT/tools/_fly_wire_report.txt"
BUILDLOG="$ROOT/tools/_fly_build.log"

# ⚠ 构建输出**必须与取证输出分开落盘**：cl.exe 的中文提示是 GBK（'正在生成代码...'
#   首字节 0xD5），而取证程序用 /utf-8 输出 UTF-8。两者混在同一个文件里会让下游
#   按 UTF-8 逐行解码的校验器抛 UnicodeDecodeError。报告文件只留取证程序自己的输出。
"$CL" /nologo /EHsc /utf-8 /std:c++20 /W3 /wd4996 \
  /Fe:"$TMPW\\fly_wire.exe" /Fo:"$TMPW\\" \
  "$BUD/_vp_fly.cpp" \
  "$APP/Packets/PlayerAuthInput.cpp" \
  "$APP/Packets/PacketBase.cpp" \
  "$APP/Crypto/BinaryWriter.cpp" \
  "$APP/Crypto/BinaryReader.cpp" > "$BUILDLOG" 2>&1
rc=$?
if [ $rc -ne 0 ]; then
  echo "compile FAILED rc=$rc (see tools/_fly_build.log)" > "$OUT"
  rm -rf "$TMPD"
  exit 1
fi

"$TMPW\\fly_wire.exe" > "$OUT" 2>&1
rc=$?
rm -rf "$TMPD"
exit $rc
