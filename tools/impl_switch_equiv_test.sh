#!/usr/bin/env bash
# ============================================================================
#  impl_switch_equiv_test.sh —— `Core/ImplSwitch.h` 的对照实验（修复版 / 两份变异版）
# ----------------------------------------------------------------------------
#  被测真身：application/Core/ImplSwitch.h（驱动同源 include，非拷贝）
#  契约：--impl=cpp|python × --no-extra-callbacks
#        -> (通道, extra_callbacks, 是否仍需 Python 启动器 init)
#
#  判据（只认退出码）：
#    1) 修复版 ⇒ exit 0（契约表的每一条都成立）
#    2) 变异版① ⇒ **非 0**（Resolve 去掉 useCpp 联动 ⇒ 「--impl=python 却不退
#                extra_callbacks」被表抓住）
#    3) 变异版② ⇒ **非 0**（PythonLauncherNeeded 丢掉 extraCallbacks 项 ⇒
#                「--no-extra-callbacks 时 init 仍必需」被表抓住）
#
#  ⚠ 变异体由真身源文件自动生成，且 `-I "$MUT_DIR"` 必须排在 `-I application`
#    之前，否则变异恒不生效、阳性对照恒过（假绿）。
#  ⚠ 期望值来源：本开关是**新增**的，无 Python 真身可 AST 派生 ⇒ 驱动里的
#    契约表是人工规格（已在驱动头部如实标注），靠下面的阳性对照证明其有检测力。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

MUT_DIR="$ROOT/build/_impl_switch_mut"
SRC="$ROOT/application/Core/ImplSwitch.h"
DRV="$ROOT/tools/impl_switch_check.cpp"
OUT_OK="$ROOT/build/_impl_switch_ok.exe"
OUT_MUT="$ROOT/build/_impl_switch_mut.exe"

CXXFLAGS="-std=c++17 -w -O1"

mkdir -p "$ROOT/build" || exit 1

echo "== [1/3] 编译修复版 =="
g++ $CXXFLAGS -I "$ROOT/application" "$DRV" -o "$OUT_OK" \
    || { echo "FAIL: 修复版编译失败"; exit 1; }
echo "OK: $OUT_OK"

echo "== [2/3] 运行修复版（期望 exit 0）=="
"$OUT_OK"
rc_ok=$?
echo "退出码 = $rc_ok"
if [ "$rc_ok" -ne 0 ]; then
    echo "[FAIL] 修复版应 exit 0，实得 $rc_ok"
    exit 1
fi

echo "== [3/3] 阳性对照：两份变异各自必须转红 =="

# 用法: run_variant <名称> <sed 表达式>
run_variant() {
    local name="$1" expr="$2"
    mkdir -p "$MUT_DIR/Core" || return 1
    sed "$expr" "$SRC" > "$MUT_DIR/Core/ImplSwitch.h" || return 1
    if cmp -s "$SRC" "$MUT_DIR/Core/ImplSwitch.h"; then
        echo "FAIL: 变异「$name」未生效（sed 未改动真身源文件）"
        return 1
    fi
    g++ $CXXFLAGS -I "$MUT_DIR" -I "$ROOT/application" "$DRV" -o "$OUT_MUT" \
        || { echo "FAIL: 变异「$name」编译失败"; return 1; }
    "$OUT_MUT" > /dev/null 2>&1
    local rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "[FAIL] 变异「$name」应转红（非 0），却 exit 0 —— 阳性对照未成立，本对照实验无检测力"
        return 1
    fi
    echo "[ OK ] 变异「$name」以非 0 退出（$rc）"
    return 0
}

run_variant "Resolve 去掉 useCpp 联动" \
    's/outExtraCallbacks = useCpp && !noExtraCallbacks;/outExtraCallbacks = !noExtraCallbacks;/' || exit 1

run_variant "PythonLauncherNeeded 丢掉 extraCallbacks 项" \
    's/return !(useCpp && extraCallbacks);/return !useCpp;/' || exit 1

echo
echo "PASS: ImplSwitch 对照实验通过（修复版 0 / 两份变异均转红）"
