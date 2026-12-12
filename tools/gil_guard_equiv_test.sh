#!/usr/bin/env bash
# ============================================================================
#  gil_guard_equiv_test.sh —— `Core/GilGuard.h` 的对照实验（修复版 / 变异版 双跑）
# ----------------------------------------------------------------------------
#  被测真身：application/Core/GilGuard.h（驱动同源 include，非拷贝）
#  场景：解释器 `Py_Initialize()` + `PyEval_SaveThread()` 之后，由**不持 GIL 的
#        子线程**调用 CPython C API（= 真身 `LoadPlugin` 进入解释器的第一步）
#
#  判据（**只认退出码**）：
#    1) 修复版 ⇒ exit 0
#    2) 变异版 ⇒ **非 0**（守卫失效 ⇒ 命中 tstate == NULL 崩溃 = 复现线上闪退）
#
#  ⚠ 变异体由真身源文件自动生成（sed 把 `PyGILState_Ensure()` 换成不取锁语句），
#    并保证 `-I "$MUT_DIR"` 排在 `-I application` **之前**，否则变异恒不生效、
#    阳性对照恒过（假绿）。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

PYHOME_C="C:/Users/Admin/AppData/Local/Programs/Python/Python312"
PYINC="$PYHOME_C/include"
PYLIB="$PYHOME_C/libs"
PYHOME_U="/c/Users/Admin/AppData/Local/Programs/Python/Python312"
PYLIB_FILE="$PYLIB/python312.lib"

MUT_DIR="$ROOT/build/_gil_guard_mut"
SRC="$ROOT/application/Core/GilGuard.h"
DRV="$ROOT/tools/gil_guard_equiv_check.cpp"
OUT_OK="$ROOT/build/_gil_guard_ok.exe"
OUT_MUT="$ROOT/build/_gil_guard_mut.exe"

CXXFLAGS="-std=c++17 -w -O1"

mkdir -p "$ROOT/build" || exit 1

echo "== [1/4] 编译修复版 =="
g++ $CXXFLAGS -I "$ROOT/application" -I "$PYINC" "$DRV" \
    -o "$OUT_OK" "$PYLIB_FILE" || { echo "FAIL: 修复版编译失败"; exit 1; }
echo "OK: $OUT_OK"

echo "== [2/4] 运行修复版（期望 exit 0）=="
PATH="$PYHOME_U:$PATH" "$OUT_OK"
rc_ok=$?
echo "退出码 = $rc_ok"
if [ "$rc_ok" -ne 0 ]; then
    echo "[FAIL] 修复版应 exit 0，实得 $rc_ok"
    exit 1
fi

echo "== [3/4] 生成守卫失效的变异副本并编译 =="
mkdir -p "$MUT_DIR/Core" || exit 1
# 变异：真身 `m_state = PyGILState_Ensure();` -> 不取锁的等价语句（其余不动）
sed 's/m_state = PyGILState_Ensure();/m_state = PyGILState_LOCKED; \/* mutated: no ensure *\//' \
    "$SRC" > "$MUT_DIR/Core/GilGuard.h" || exit 1
if cmp -s "$SRC" "$MUT_DIR/Core/GilGuard.h"; then
    echo "FAIL: 变异未生效（sed 未改动真身源文件）"; exit 1
fi
g++ $CXXFLAGS -I "$MUT_DIR" -I "$ROOT/application" -I "$PYINC" "$DRV" \
    -o "$OUT_MUT" "$PYLIB_FILE" || { echo "FAIL: 变异版编译失败"; exit 1; }
echo "OK: $OUT_MUT（变异体已生效）"

echo "== [4/4] 运行变异版（期望**非 0**，即崩溃复现）=="
PATH="$PYHOME_U:$PATH" "$OUT_MUT"
rc_mut=$?
echo "退出码 = $rc_mut"
if [ "$rc_mut" -eq 0 ]; then
    echo "[FAIL] 变异版应崩溃（非 0），却 exit 0 —— 阳性对照未成立，本对照实验无检测力"
    exit 1
fi
echo "[ OK ] 变异版以非 0 退出（$rc_mut）= 无 GIL 调用确实崩溃，闪退根因复现"

echo
echo "PASS: GilGuard 对照实验通过（修复版 0 / 变异版 $rc_mut）"
