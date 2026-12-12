#!/usr/bin/env bash
# 收工 L3 全量回归入口（第 74 轮新增，配合「分层验证」约定）。
#
# 一次跑完最外层三件事：
#   ① 全部守门器 tools/_audit_*.py —— 每个跑 `--selftest` + 正式检查；
#   ② 全部对照实验 tools/*_test.sh；
#   ③ ctest（tools/CMakeLists.txt，含 block_nbt_target 等 10 个目标）。
#
# ⚠⚠ 判据约定：守门器的摘要行里可能带「FAIL = 0」字样 ⇒ **用 `grep FAIL` 会把它当成命中**
#   （第 72 轮踩过）。本脚本一律**只看退出码**，命中行一律打 `[BAD ]` 而不是 `[FAIL]`。
#
# 用法：bash tools/run_all_checks.sh [--no-ctest] [--only-audit] [--only-tests]
# 报告：tools/_run_all_checks_report.txt（同时回显）
set -u

ROOT="E:/source_code/Vector_312/Vector"
PY="${PY:-python}"
REPORT="$ROOT/tools/_run_all_checks_report.txt"
DOLOG="${TMPDIR:-/tmp}/l3_logs"
mkdir -p "$DOLOG"

WANT_CTEST=1
WANT_AUDIT=1
WANT_TESTS=1
for a in "$@"; do
  case "$a" in
    --no-ctest)   WANT_CTEST=0 ;;
    --only-audit) WANT_CTEST=0; WANT_TESTS=0 ;;
    --only-tests) WANT_CTEST=0; WANT_AUDIT=0 ;;
  esac
done

rc=0

{
  echo "==== L3 全量回归 ===="
  date

  if [ "$WANT_AUDIT" -eq 1 ]; then
    echo ""
    echo "---- 1. 守门器（只看退出码）----"
    nOk=0; nBad=0
    for f in "$ROOT"/tools/_audit_*.py; do
      b="${f##*/}"; b="${b%.py}"
      "$PY" "$f" --selftest > "$DOLOG/${b}.selftest.log" 2>&1; s1=$?
      "$PY" "$f"          > "$DOLOG/${b}.real.log"     2>&1; s2=$?
      if [ "$s1" -eq 0 ] && [ "$s2" -eq 0 ]; then
        nOk=$((nOk+1)); echo "  [ OK ] $b  selftest=0 real=0"
      else
        nBad=$((nBad+1)); rc=1
        echo "  [BAD ] $b  selftest=$s1 real=$s2   (log: $DOLOG/${b}.*.log)"
      fi
    done
    echo "  守门器小计：OK=$nOk BAD=$nBad"
  fi

  if [ "$WANT_TESTS" -eq 1 ]; then
    echo ""
    echo "---- 2. 对照实验 / 测试脚本 ----"
    nOk=0; nBad=0
    for f in "$ROOT"/tools/*_test.sh; do
      b="${f##*/}"
      bash "$f" > "$DOLOG/${b}.log" 2>&1; s=$?
      if [ "$s" -eq 0 ]; then
        nOk=$((nOk+1)); echo "  [ OK ] $b"
      else
        nBad=$((nBad+1)); rc=1
        echo "  [BAD ] $b rc=$s   (log: $DOLOG/${b}.log)"
      fi
    done
    echo "  测试脚本小计：OK=$nOk BAD=$nBad"
  fi

  if [ "$WANT_CTEST" -eq 1 ]; then
    echo ""
    echo "---- 3. ctest ----"
    # ⚠ 必须先清「大小写重复的代理变量」，否则 cmake 报
    #   `No CMAKE_CXX_COMPILER could be found`（实为 MSB6001，见 memory 册 10）。
    unset https_proxy HTTPS_PROXY http_proxy HTTP_PROXY
    if ( cd "$ROOT" \
         && cmake -S tools -B build_tools -G "Visual Studio 17 2022" -A x64 \
              > "$DOLOG/cmake_config.log" 2>&1 \
         && cmake --build build_tools --config Release > "$DOLOG/cmake_build.log" 2>&1 \
         && ctest --test-dir build_tools -C Release > "$DOLOG/ctest.log" 2>&1 ); then
      echo "  [ OK ] ctest"
      grep -E "tests passed|tests failed" "$DOLOG/ctest.log" 2>/dev/null | sed 's/^/      /'
    else
      rc=1
      echo "  [BAD ] ctest（log: $DOLOG/cmake_config.log / cmake_build.log / ctest.log）"
      tail -20 "$DOLOG/ctest.log" 2>/dev/null | sed 's/^/      /'
    fi
  fi

  echo ""
  echo "==== 汇总：rc=$rc（0 = 全绿）===="
} > "$REPORT" 2>&1

cat "$REPORT"
exit $rc
