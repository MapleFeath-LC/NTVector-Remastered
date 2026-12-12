#!/usr/bin/env bash
# SubChunkCodec（TranslateChunkNBT 的落点）对照实验（第 68 轮）。
#
# 判据：20 条用例全过 = 各档位宽/多层/零层的 Decode->Encode 逐字节闭合、
# 畸形输入判失败、反例（改 1 字节必须不相等）成立、缓存键负数取整正确。
#
# 用法：bash tools/subchunk_codec_test.sh
# 退出码：0 = 全过；1 = 有 FAIL 或编译失败。
set -u
ROOT="E:/source_code/Vector_312/Vector"
GXX="${GXX:-/d/sbp/c/bin/g++}"
OUT="${TMPDIR:-/tmp}/subchunk_codec_test.exe"

"$GXX" -std=c++20 -I "$ROOT/application" -O0 \
  "$ROOT/tools/subchunk_codec_test.cpp" -o "$OUT" || { echo "BUILD FAILED"; exit 1; }
"$OUT"
exit $?
