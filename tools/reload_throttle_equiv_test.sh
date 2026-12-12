#!/usr/bin/env bash
# ============================================================================
#  reload_throttle_equiv_test.sh —— 热重载节流（单插件 10 秒窗口）的对照实验
# ----------------------------------------------------------------------------
#  被测真身：application/Core/PluginManager.h 的 PluginLogic::PlanReloads /
#            MarkReloadDone（驱动同源 include，非拷贝）
#
#  ⚠ 期望值来源：本层是**新增**逻辑（宿主侧重载节流），无 Python 真身可 AST
#    派生 ⇒ tools/reload_throttle_check.cpp 里的契约表是人工规格（已在驱动
#    头部如实标注），其检测力由下面四条阳性对照证明。
#
#  判据（只认退出码）：
#    1) 修复版 ⇒ exit 0
#    2) 变异① 窗口归零      ⇒ 非 0（「窗口内不执行 / 到期补一次」全线崩）
#    3) 变异② 完成时刻归零  ⇒ 非 0（窗口起点错位，间隔缩水）
#    4) 变异③ 「已推迟」恒记 ⇒ 非 0（1.5s 轮询刷屏）
#    5) 变异④ 卸载检查失效  ⇒ 非 0（已卸载插件仍被重载）
#
#  ⚠ 变异体由真身源文件自动生成，且 -I "$MUT_DIR" 必须排在 -I application
#    之前，否则变异恒不生效、阳性对照恒过（假绿）。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MUT_DIR="$ROOT/build/_reload_throttle_mut"
SRC="$ROOT/application/Core/PluginManager.h"
DRV="$ROOT/tools/reload_throttle_check.cpp"
OUT_OK="$ROOT/build/_reload_throttle_ok.exe"
OUT_MUT="$ROOT/build/_reload_throttle_mut.exe"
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

run_variant() {
    local name="$1" expr="$2"
    mkdir -p "$MUT_DIR/Core" || return 1
    sed "$expr" "$SRC" > "$MUT_DIR/Core/PluginManager.h" || return 1
    if cmp -s "$SRC" "$MUT_DIR/Core/PluginManager.h"; then
        echo "[FAIL] 变异未生效（sed 未改动真身源文件）：$name"
        return 1
    fi
    g++ $CXXFLAGS -I "$MUT_DIR" -I "$ROOT/application" "$DRV" -o "$OUT_MUT" \
        || { echo "[FAIL] 变异版编译失败：$name"; return 1; }
    "$OUT_MUT" >/dev/null 2>&1
    local rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "[FAIL] 变异版应转红（非 0），却 exit 0：$name —— 阳性对照未成立"
        return 1
    fi
    echo "[ OK ] 变异转红（exit=$rc）：$name"
    return 0
}

echo "== [3/3] 阳性对照：四条变异各自必须转红 =="
run_variant "窗口归零（节流形同虚设）" \
    's/const long long kReloadMinIntervalMs = 10000;/const long long kReloadMinIntervalMs = 0;/' || exit 1
run_variant "完成时刻不推进（窗口起点错位）" \
    's/it->second.lastMs = nowMs;/it->second.lastMs = 0;/' || exit 1
run_variant "「已推迟」恒记（1.5s 轮询刷屏）" \
    's/if (!it->second.deferLogged) {/if (true) {/' || exit 1
run_variant "卸载检查失效（已卸载插件仍重载）" \
    's/if (loaded.find(it->first) == loaded.end()) {/if (false) {/' || exit 1

echo
echo "PASS: 热重载节流对照实验通过（修复版 0 / 四条变异均转红）"
