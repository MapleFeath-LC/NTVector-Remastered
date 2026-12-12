#!/usr/bin/env bash
# SetHealth(42) / UpdatePlayerGameType(151) / TickSync(23) 解析对照实验（第 68 轮）。
#
# 判据：14 条用例全过 = Packets/ClientStatePackets.h 的解析与 FFM/gophertunnel 契约一致，
# 且截断输入被判失败、反例（按错误口径解必须不同）成立。
#
# 用法：bash tools/client_state_parse_test.sh
# 退出码：0 = 全过；1 = 有 FAIL 或编译失败。
set -u
ROOT="E:/source_code/Vector_312/Vector"
GXX="${GXX:-/d/sbp/c/bin/g++}"
# 产物落系统临时目录，不污染 tools/
OUT="${TMPDIR:-/tmp}/client_state_parse_test.exe"

"$GXX" -std=c++20 -I "$ROOT/application" -O0 \
  "$ROOT/tools/client_state_parse_test.cpp" -o "$OUT" || { echo "BUILD FAILED"; exit 1; }
"$OUT"
exit $?
