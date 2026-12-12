#!/usr/bin/env bash
# ============================================================================
#  event_presence_equiv_test.sh —— `Core/EventPresenceLogic.h` 的对照实验（双跑）
# ----------------------------------------------------------------------------
#  被测真身：application/Core/EventPresenceLogic.h（驱动同源 include，非拷贝）
#  契约：线程本地存在性缓存 -> 可否走「无 GIL 快路径」
#
#  判据（只认退出码）：
#    1) 修复版 ⇒ exit 0（契约表每一条都成立）
#    2) 变异版① ⇒ **非 0**（CacheValid 去掉版本比较 ⇒ 版本一变仍复用旧结论 ⇒
#                「版本变化/版本回退」两条被表抓住 —— 这正是「静默丢事件」的形状）
#    3) 变异版② ⇒ **非 0**（NoHandlersFast 恒返回 true ⇒
#                「有监听者不得跳过 / name=nullptr 不放行」被表抓住）
#
#  ⚠ 变异体由真身源文件自动生成，且 `-I "$MUT_DIR"` 必须排在 `-I application`
#    之前，否则变异恒不生效、阳性对照恒过（假绿）。
#  ⚠ 期望值来源：本层是新增逻辑，无 Python 真身可 AST 派生 ⇒ 驱动里的契约表是
#    人工规格（已在驱动头部如实标注），靠下面两条阳性对照证明其有检测力。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

MUT_DIR="$ROOT/build/_event_presence_mut"
SRC="$ROOT/application/Core/EventPresenceLogic.h"
DRV="$ROOT/tools/event_presence_check.cpp"
OUT_OK="$ROOT/build/_event_presence_ok.exe"
OUT_MUT="$ROOT/build/_event_presence_mut.exe"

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

# 生成变异副本、编译并断言必须转红。
#   $1 = 用例名   $2 = sed 表达式
run_variant() {
    local name="$1" expr="$2"
    mkdir -p "$MUT_DIR" || return 1
    sed "$expr" "$SRC" > "$MUT_DIR/EventPresenceLogic.h" || return 1
    if cmp -s "$SRC" "$MUT_DIR/EventPresenceLogic.h"; then
        echo "[FAIL] 变异未生效（sed 未改动真身源文件）：$name"
        return 1
    fi
    g++ $CXXFLAGS -I "$MUT_DIR" -I "$ROOT/application" "$DRV" -o "$OUT_MUT" \
        || { echo "[FAIL] 变异版编译失败：$name"; return 1; }
    "$OUT_MUT" >/dev/null 2>&1
    local rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "[FAIL] 变异版应转红（非 0），却 exit 0：$name —— 阳性对照未成立，本对照实验无检测力"
        return 1
    fi
    echo "[ OK ] 变异转红（exit=$rc）：$name"
    return 0
}

echo "== [3/3] 阳性对照：两条变异各自必须转红 =="
run_variant "CacheValid 去掉版本比较（陈旧否定不再作废）" \
    's/c.version == version [&][&] //' || exit 1
run_variant "NoHandlersFast 恒返回 true（一律跳过派发）" \
    's/    return !c.present;/    return true;/' || exit 1

echo
echo "PASS: EventPresenceLogic 对照实验通过（修复版 0 / 两条变异均转红）"
