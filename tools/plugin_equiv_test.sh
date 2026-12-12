#!/usr/bin/env bash
# ============================================================================
#  plugin_equiv_test.sh —— PluginLogic 纯逻辑层 vs 真身 init.py 的对照实验
# ----------------------------------------------------------------------------
#  1) 用 tools/_gen_plugin_cases.py 从真身 AST 逐字抽取 `_file_to_plugin` /
#     `_scan_changes`，真跑出期望值（禁手写）。
#  2) 编译 tools/plugin_equiv_check.cpp（只依赖 PluginManager.h 的 inline 逻辑层）。
#  3) 双跑比对。
#  4) 阳性对照：自动从真身头文件生成「改坏副本」，`-I` 必须排在 `-I application`
#     **之前**，否则变异恒不生效、阳性对照恒过（假绿）。
# ============================================================================
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

PY="C:/Users/Admin/.workbuddy/binaries/python/versions/3.13.12/python.exe"
[ -x "$PY" ] || PY="python"

CXXFLAGS_COMMON="-std=c++17 -O1 -w"
mkdir -p build

echo "=== 1/4 生成期望用例（真身 AST 逐字抽取） ==="
PYTHONIOENCODING=utf-8 "$PY" tools/_gen_plugin_cases.py > tools/_plugin_cases.inc || {
    echo "FAIL: 用例生成失败"; exit 1;
}
echo "OK: tools/_plugin_cases.inc"

echo "=== 2/4 编译被测驱动 ==="
g++ $CXXFLAGS_COMMON -I application tools/plugin_equiv_check.cpp \
    -o build/plugin_equiv_check.exe || { echo "FAIL: 编译失败"; exit 1; }
echo "OK"

echo "=== 3/4 真身 vs 被测 ==="
./build/plugin_equiv_check.exe > build/_plugin_equiv_out.txt 2>&1
real_exit=$?
tail -3 build/_plugin_equiv_out.txt

echo "=== 4/4 阳性对照（改坏副本必须失败） ==="
# 变异副本落在 build/ 内（工程内可写目录；系统临时目录会被 delete-guard 拦）
MUT_DIR="build/_plugin_mut"
mkdir -p "$MUT_DIR/Core"
# 变异：`_file_to_plugin` 的 .py 后缀裁剪长度 3 -> 2
sed 's/rel.size() - 3/rel.size() - 2/' application/Core/PluginManager.h \
    > "$MUT_DIR/Core/PluginManager.h"
if cmp -s application/Core/PluginManager.h "$MUT_DIR/Core/PluginManager.h"; then
    echo "FAIL: 变异未生效（副本与真身相同）"; exit 1
fi
# ⚠ -I "$MUT_DIR" 必须在 -I application 之前：include 按 -I 顺序解析
g++ $CXXFLAGS_COMMON -I "$MUT_DIR" -I application tools/plugin_equiv_check.cpp \
    -o build/_plugin_equiv_mut.exe || { echo "FAIL: 变异体编译失败"; exit 1; }
./build/_plugin_equiv_mut.exe > build/_plugin_equiv_mut_out.txt 2>&1
mut_exit=$?
tail -2 build/_plugin_equiv_mut_out.txt

if [ "$real_exit" -ne 0 ]; then
    echo "RESULT: FAIL（真身对照未通过，fail>0）"; exit 1
fi
if [ "$mut_exit" -eq 0 ]; then
    echo "RESULT: FAIL（阳性对照未失败 —— 实验不成立）"; exit 1
fi
echo "RESULT: PASS（真身 fail=0；阳性对照按预期失败）"
exit 0
