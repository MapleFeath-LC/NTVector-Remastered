#!/usr/bin/env bash
# ============================================================================
#  crash_guard_test.sh —— `Core/CrashGuard` 的对照实验（真崩 / 变异版 双跑）
# ----------------------------------------------------------------------------
#  被测真身：application/Core/CrashGuard.{h,cpp}（同源 include + 同源编译）
#
#  判据（每条都必须跑出来，不看"应该有"）：
#    ① ok     ：正常退出 rc=0，crash.log 里**只有** session start，无任何崩溃段
#    ② report ：ReportFatal() 落盘（且进程**不死**，rc=0）
#    ③ throw  ：未捕获 C++ 异常 -> crash.log 出现 reason : std::terminate，rc!=0
#    ④ segv   ：向空指针写 -> crash.log 出现 native exception / fatal signal，rc!=0
#    ⑤ 阳性对照：把安装调用变异掉后重编，跑 throw -> crash.log **不得**出现
#               std::terminate 记录（证明 ③ 的落盘确实由守卫造成，不是进程死亡本身）
#
#  ⚠ 变异体由真身源文件自动生成，`-I "$MUT_DIR"` 必须排在 `-I application` 之前。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

SRC="$ROOT/application/Core/CrashGuard.cpp"
SRC_H="$ROOT/application/Core/CrashGuard.h"
DRV="$ROOT/tools/crash_guard_check.cpp"
MUT_DIR="$ROOT/build/_crash_guard_mut"
OUT_OK="$ROOT/build/_crash_guard_ok.exe"
OUT_MUT="$ROOT/build/_crash_guard_mut.exe"
WORK="$ROOT/build/_crash_guard_cases"

CXXFLAGS="-std=c++17 -w -O1"

FAILS=0
RC=0
note_fail() { echo "[FAIL] $*"; FAILS=$((FAILS + 1)); }

# RUN <exe> <mode> [case_name]  -> 全局 RC；工作目录 = $WORK/<case_name>
# ⚠ case_name 必须能区分「修复版」与「变异版」的同一 mode —— 否则变异版会读到
#   修复版上一次跑留下的 crash.log，阳性对照假绿。
RUN() {
    local exe="$1" mode="$2" casename="${3:-$2}"
    local dir="$WORK/$casename"
    rm -rf "$dir"; mkdir -p "$dir" || { RC=99; return; }
    ( cd "$dir" && "$exe" "$mode" >run.out 2>&1 )
    RC=$?
}

# HAS <file> <pattern>  -> 0/1
HAS() { [ -f "$1" ] && grep -q -- "$2" "$1"; }

mkdir -p "$ROOT/build" || exit 1

echo "== [1/7] 编译修复版 =="
g++ $CXXFLAGS -I "$ROOT/application" "$DRV" "$SRC" -o "$OUT_OK" \
    || { echo "FAIL: 修复版编译失败"; exit 1; }
echo "OK: $OUT_OK"

echo "== [2/7] ok：正常退出不得留下崩溃记录 =="
RUN "$OUT_OK" ok
LOG="$WORK/ok/crash.log"
echo "退出码 = $RC"
[ "$RC" -eq 0 ] || note_fail "ok 模式应 rc=0，实得 $RC"
HAS "$LOG" "reason : session start" || note_fail "ok 模式未写出 session start 会话头"
for pat in "reason : ReportFatal" "reason : std::terminate" "native exception" "fatal signal"; do
    if HAS "$LOG" "$pat"; then note_fail "ok 模式不应出现崩溃记录（命中 '$pat'）"; fi
done

echo "== [3/7] report：ReportFatal 落盘且进程不死 =="
RUN "$OUT_OK" report
LOG="$WORK/report/crash.log"
echo "退出码 = $RC"
[ "$RC" -eq 0 ] || note_fail "report 模式不应终结进程，实得 rc=$RC"
HAS "$LOG" "reason : ReportFatal" || note_fail "report 模式未写出 ReportFatal 记录"

echo "== [4/7] throw：未捕获 C++ 异常必须落盘 =="
RUN "$OUT_OK" throw
LOG="$WORK/throw/crash.log"
echo "退出码 = $RC"
[ "$RC" -ne 0 ] || note_fail "throw 模式应非 0 退出，实得 0"
HAS "$LOG" "reason : std::terminate" || note_fail "throw 模式未写出 std::terminate 记录"

echo "== [5/7] segv：真实访问违例必须落盘 =="
RUN "$OUT_OK" segv
LOG="$WORK/segv/crash.log"
echo "退出码 = $RC"
[ "$RC" -ne 0 ] || note_fail "segv 模式应非 0 退出，实得 0"
if HAS "$LOG" "native exception" || HAS "$LOG" "fatal signal"; then
    echo "[ OK ] 崩溃现场已写入 $LOG"
else
    note_fail "segv 模式未写出原生死因记录（native exception / fatal signal）"
fi

echo "== [6/7] 阳性对照：变异掉安装调用后，throw 不得再落盘 =="
mkdir -p "$MUT_DIR/Core" || exit 1
cp "$SRC_H" "$MUT_DIR/Core/CrashGuard.h" || exit 1
sed -e 's|::SetUnhandledExceptionFilter(OnUnhandledException);|/* mutated: no SEH filter */|' \
    -e 's|std::set_terminate(OnTerminate);|/* mutated: no terminate handler */|' \
    -e 's|::signal(SIGABRT, OnAbortSignal);|/* mutated: no abort handler */|' \
    -e 's|::sigaction(sig, &sa, nullptr);|/* mutated: no signal handler */|' \
    "$SRC" > "$MUT_DIR/Core/CrashGuard.cpp" || exit 1
if cmp -s "$SRC" "$MUT_DIR/Core/CrashGuard.cpp"; then
    echo "FAIL: 变异未生效（sed 未改动真身源文件）"; exit 1
fi
g++ $CXXFLAGS -I "$MUT_DIR" -I "$ROOT/application" "$DRV" "$MUT_DIR/Core/CrashGuard.cpp" \
    -o "$OUT_MUT" || { echo "FAIL: 变异版编译失败"; exit 1; }

RUN "$OUT_MUT" throw mut_throw
LOG="$WORK/mut_throw/crash.log"
echo "退出码 = $RC"
[ "$RC" -ne 0 ] || note_fail "变异版 throw 应非 0 退出，实得 0"
if HAS "$LOG" "reason : std::terminate"; then
    note_fail "变异版仍写出 std::terminate 记录 —— 阳性对照未成立，本实验无检测力"
else
    echo "[ OK ] 变异版未写出终止记录 = 第 4 步的落盘确实由守卫造成"
fi

echo "== [7/7] POSIX 分支语法验证（本机是 Windows 工具链，该分支不会被自然编译）=="
# 做法：把源文件里所有「恰好是 #if defined(_WIN32)」的行翻成 #if 0 ⇒ 选中 #else 分支，
# 再用 tools/_posix_syntax_shim.h 补上 MinGW 缺的 POSIX 声明（sigaction / SA_* /
# SIGBUS / gmtime_r）。⚠ 该桩只做**语法验证**，平台 API 的真实行为由 Linux/Termux
# 构建负责。在真正的 POSIX 主机上桩为空、翻转也无副作用，故步骤可移植。
POSIX_DIR="$ROOT/build/_crash_guard_posix"
mkdir -p "$POSIX_DIR" || exit 1
sed -e 's/^#if defined(_WIN32)$/#if 0/' \
    -e 's/^#if defined(_WIN32) && !defined(_MSC_VER)$/#if 0/' \
    "$SRC" > "$POSIX_DIR/CrashGuard_posix.cpp" || exit 1
cp "$SRC_H" "$POSIX_DIR/CrashGuard.h" || exit 1
if ! grep -q '^#if 0' "$POSIX_DIR/CrashGuard_posix.cpp"; then
    note_fail "POSIX 语法验证的翻转未生效（源文件的 #if defined(_WIN32) 形态变了？）"
elif g++ -std=c++17 -w -fsyntax-only -include "$ROOT/tools/_posix_syntax_shim.h" \
        "$POSIX_DIR/CrashGuard_posix.cpp"; then
    echo "[ OK ] POSIX 分支（sigaction / backtrace / SafeBuf 信号路径）语法通过"
else
    note_fail "POSIX 分支语法验证失败（Linux/Termux 构建会炸）"
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "PASS: CrashGuard 对照实验通过（ok/report/throw/segv + 阳性对照 + POSIX 语法）"
    exit 0
fi
echo "FAIL: CrashGuard 对照实验有 $FAILS 项不成立"
exit 1
