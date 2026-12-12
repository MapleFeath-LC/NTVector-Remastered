#!/usr/bin/env bash
# ============================================================================
#  mcp_packer_equiv_test.sh —— McpPacker 与真身 init.py 打包链的对照实验
# ----------------------------------------------------------------------------
#  1) tools/_gen_mcp_packer_cases.py 从真身 AST 逐字抽取 neox_hash / encode_mcs /
#     encode_redirect_mcs / pack_mcp，真跑出期望值（禁手写）。
#  2) 编译 tools/mcp_packer_equiv_check.cpp（只依赖 McpPacker.h 的 inline 逻辑层）。
#  3) 双跑比对。
#  4) 阳性对照：自动生成「改坏副本」（把两张表的稳定排序键反向），
#     `-I` 必须排在 `-I application` **之前**，否则变异恒不生效、阳性对照恒过。
#
#  ⚠ 不覆盖 `compile_py`：marshal 字节与解释器版本强绑定，跨版本比较无意义。
#    对照改为让真身产出编码数据、C++ 消费同一批数据，只比「编码 + 布局 + 写出」。
# ============================================================================
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

PY="C:/Users/Admin/.workbuddy/binaries/python/versions/3.13.12/python.exe"
[ -x "$PY" ] || PY="python"

ZLIB="application/include/zlib-1.3.1"
CXXFLAGS_COMMON="-std=c++17 -O1 -w"
mkdir -p build

echo "=== 1/5 编译 zlib（工程以源码形式编入，对照驱动需自行链接） ==="
for f in adler32 compress crc32 deflate trees zutil; do
    if [ ! -f "build/_zlib_$f.o" ]; then
        gcc -c -O1 -w -I "$ZLIB" "$ZLIB/$f.c" -o "build/_zlib_$f.o" || {
            echo "FAIL: zlib 编译失败: $f"; exit 1; }
    fi
done
echo "OK ($(ls build/_zlib_*.o | wc -l) objects)"

echo "=== 2/5 生成期望用例（真身 AST 逐字抽取） ==="
PYTHONIOENCODING=utf-8 "$PY" tools/_gen_mcp_packer_cases.py > tools/_mcp_packer_cases.inc || {
    echo "FAIL: 用例生成失败"; exit 1; }
echo "OK: tools/_mcp_packer_cases.inc"

echo "=== 3/5 编译被测驱动 ==="
g++ $CXXFLAGS_COMMON -I application -I "$ZLIB" tools/mcp_packer_equiv_check.cpp \
    build/_zlib_*.o -o build/mcp_packer_equiv_check.exe || { echo "FAIL: 编译失败"; exit 1; }
echo "OK"

echo "=== 4/5 真身 vs 被测 ==="
./build/mcp_packer_equiv_check.exe > build/_mcp_packer_out.txt 2>&1
real_exit=$?
tail -3 build/_mcp_packer_out.txt

echo "=== 5/5 阳性对照（改坏副本必须失败） ==="
MUT_DIR="build/_mcp_packer_mut"
mkdir -p "$MUT_DIR/Core"
# 变异：两张表的稳定排序键反向 ⇒ 目录表/文件表顺序错乱 ⇒ 端到端字节必然不同
sed 's/return a\.first < b\.first;/return a.first > b.first;/g' application/Core/McpPacker.h \
    > "$MUT_DIR/Core/McpPacker.h"
if cmp -s application/Core/McpPacker.h "$MUT_DIR/Core/McpPacker.h"; then
    echo "FAIL: 变异未生效（副本与真身相同）"; exit 1
fi
g++ $CXXFLAGS_COMMON -I "$MUT_DIR" -I application -I "$ZLIB" \
    tools/mcp_packer_equiv_check.cpp build/_zlib_*.o -o build/_mcp_packer_mut.exe || {
    echo "FAIL: 变异体编译失败"; exit 1; }
./build/_mcp_packer_mut.exe > build/_mcp_packer_mut_out.txt 2>&1
mut_exit=$?
tail -2 build/_mcp_packer_mut_out.txt

if [ "$real_exit" -ne 0 ]; then
    echo "RESULT: FAIL（真身对照未通过，fail>0）"; exit 1
fi
if [ "$mut_exit" -eq 0 ]; then
    echo "RESULT: FAIL（阳性对照未失败 —— 实验不成立）"; exit 1
fi
echo "RESULT: PASS（真身 fail=0；阳性对照按预期失败）"
exit 0
