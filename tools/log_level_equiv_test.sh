#!/usr/bin/env bash
# ============================================================================
#  log_level_equiv_test.sh —— `Core/LogLevelLogic.h` 的对照实验（修复版 / 变异版 双跑）
# ----------------------------------------------------------------------------
#  被测真身：application/Core/LogLevelLogic.h（驱动同源 include，非拷贝）
#  契约：--logger= 取值 -> 等级；等级 × 类别位 -> 是否放行
#
#  判据（只认退出码）：
#    1) 修复版 ⇒ exit 0（契约表的每一条都成立）
#    2) 变异版① ⇒ **非 0**（ShouldEmit 去掉等级裁剪 ⇒ 恒放行 ⇒
#                「ErrorOnly 裁掉 warn/info/category==0」四条被表抓住）
#    3) 变异版② ⇒ **非 0**（ParseLevel 把 error 解析成 All ⇒
#                「ParseLevel.level」对 error/ERROR/Error/err/... 全转红）
#    4) 端到端（集成层）⇒ 真实 Logger 在 all 下九条入口全输出、
#                在 error 下只保留三条 error 标记 —— 证明等级闸门确实落在
#                log / logv / log_(char*) / log_(std::string) / LOG 宏 五个入口上
#                （纯逻辑对照证明不了这一点）。
#    5) 端到端（VERBOSE 维度）⇒ 默认（不带 verbose）[T]verbose-dbg 必须**不出现**；
#                verbose=pre（先 setVerbose 再 initialize）与 verbose=post（后设）
#                两种顺序下必须**出现** —— 证明 VERBOSE 是独立维度、initialize()
#                冲不掉它，且默认确实关闭（第 98 轮的回归判据）。
#
#  ⚠ 变异体由真身源文件自动生成，且 `-I "$MUT_DIR"` 必须排在 `-I application`
#    之前，否则变异恒不生效、阳性对照恒过（假绿）。
#  ⚠ 期望值来源：本开关（--logger 的等级维度）是**新增**的，无 Python 真身可
#    AST 派生 ⇒ 驱动里的契约表是人工规格（已在驱动头部如实标注），靠下面的
#    两个阳性对照证明其有检测力。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

MUT_DIR="$ROOT/build/_log_level_mut"
SRC="$ROOT/application/Core/LogLevelLogic.h"
DRV="$ROOT/tools/log_level_check.cpp"
OUT_OK="$ROOT/build/_log_level_ok.exe"
OUT_MUT="$ROOT/build/_log_level_mut.exe"

CXXFLAGS="-std=c++17 -w -O1"

mkdir -p "$ROOT/build" || exit 1

echo "== [1/5] 编译修复版 =="
g++ $CXXFLAGS -I "$ROOT/application" "$DRV" -o "$OUT_OK" \
    || { echo "FAIL: 修复版编译失败"; exit 1; }
echo "OK: $OUT_OK"

echo "== [2/5] 运行修复版（期望 exit 0）=="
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
    mkdir -p "$MUT_DIR/Core" || return 1
    sed "$expr" "$SRC" > "$MUT_DIR/Core/LogLevelLogic.h" || return 1
    if cmp -s "$SRC" "$MUT_DIR/Core/LogLevelLogic.h"; then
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

echo "== [3/5] 阳性对照：两条变异各自必须转红 =="
run_variant "ShouldEmit 去掉等级裁剪（恒放行）" \
    's/return lv == Level::All || (category & kErrorBit) != 0;/return true;/' || exit 1
run_variant "ParseLevel 把 error 解析成 All" \
    's/out = Level::ErrorOnly;/out = Level::All;/' || exit 1

echo "== [4/5] 端到端：真实 Logger 的等级过滤 =="
OUT_HARNESS="$ROOT/build/_log_level_harness.exe"
g++ $CXXFLAGS -I "$ROOT/application" \
    "$ROOT/tools/log_level_harness.cpp" \
    "$ROOT/application/Core/Logger.cpp" \
    "$ROOT/application/Core/StartupParams.cpp" \
    -o "$OUT_HARNESS" \
    || { echo "FAIL: harness 编译失败"; exit 1; }

OUT_ALL="$("$OUT_HARNESS" all 2>&1)"
OUT_ERR="$("$OUT_HARNESS" error 2>&1)"
e2e_fail=0

# ① all：九条标记（覆盖五个出口）必须全部出现
for tag in cat-info cat-warn cat-error logv-info logv-error \
           logp-warn logs-info macro-info macro-error; do
    if printf '%s\n' "$OUT_ALL" | grep -qF "[T]$tag"; then
        echo "[ OK ] all 含 [T]$tag"
    else
        echo "[FAIL] all 缺 [T]$tag（All 等级不得裁掉任何输出）"
        e2e_fail=1
    fi
done

# ② error：只保留三条错误标记
for tag in cat-error logv-error macro-error; do
    if printf '%s\n' "$OUT_ERR" | grep -qF "[T]$tag"; then
        echo "[ OK ] error 含 [T]$tag"
    else
        echo "[FAIL] error 缺 [T]$tag（错误日志被裁掉了）"
        e2e_fail=1
    fi
done

# ③ error：其余六个出口必须全部静默
for tag in cat-info cat-warn logv-info logp-warn logs-info macro-info; do
    if printf '%s\n' "$OUT_ERR" | grep -qF "[T]$tag"; then
        echo "[FAIL] error 不该含 [T]$tag（等级闸门在这条入口上失效）"
        e2e_fail=1
    else
        echo "[ OK ] error 不含 [T]$tag"
    fi
done

[ "$e2e_fail" -eq 0 ] || { echo "FAIL: 端到端等级过滤不符预期"; exit 1; }

echo "== [5/5] 端到端：VERBOSE 独立维度（默认关 / --verbose 开，pre 与 post 两种顺序）=="
OUT_V0="$("$OUT_HARNESS" all       2>&1)"   # 默认：不开 VERBOSE
OUT_VP="$("$OUT_HARNESS" all pre   2>&1)"   # setVerbose 先于 initialize
OUT_VQ="$("$OUT_HARNESS" all post  2>&1)"   # setVerbose 后于 initialize
v_fail=0
if printf '%s\n' "$OUT_V0" | grep -qF "[T]verbose-dbg"; then
    echo "[FAIL] 默认（不带 --verbose）不该出现 [T]verbose-dbg —— VERBOSE 未被默认关闭"
    v_fail=1
else
    echo "[ OK ] 默认不含 [T]verbose-dbg（VERBOSE 默认关闭）"
fi
for pair in "pre:$OUT_VP" "post:$OUT_VQ"; do
    mode="${pair%%:*}"; out="${pair#*:}"
    if printf '%s\n' "$out" | grep -qF "[T]verbose-dbg"; then
        echo "[ OK ] verbose=$mode 含 [T]verbose-dbg（独立维度未被 initialize 冲掉）"
    else
        echo "[FAIL] verbose=$mode 缺 [T]verbose-dbg（VERBOSE 独立维度失效）"
        v_fail=1
    fi
done
[ "$v_fail" -eq 0 ] || { echo "FAIL: VERBOSE 维度不符预期"; exit 1; }

echo
echo "PASS: LogLevelLogic 对照实验通过（修复版 0 / 两条变异均转红 / 端到端等级与 VERBOSE 全过）"
