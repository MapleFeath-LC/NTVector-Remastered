#!/bin/sh
# msgpack_compat_check 的编译+运行入口（参照 msgpack_depth_test.sh 模式）。
# 在 Linux / Termux / Git Bash 上直接：sh tools/msgpack_compat_test.sh
#
# 含【阳性对照】：从真身 MsgPackCompat.h 自动生成一份把 write_str 的
# raw16(0xDA) 改回 str8(0xD9) 的副本，同驱动双跑 —— 副本必须失败。
set -u
cd "$(dirname "$0")/.."

mkdir -p build
RC=0

if [ ! -s tools/_msgpack_cases.inc ]; then
  echo "== regenerating tools/_msgpack_cases.inc =="
  if command -v python >/dev/null 2>&1; then
    python tools/_gen_msgpack_cases.py > tools/_msgpack_cases.inc 2>/dev/null || true
  fi
  if [ ! -s tools/_msgpack_cases.inc ]; then
    echo "[BAD ] tools/_msgpack_cases.inc missing and cannot be regenerated"
    exit 1
  fi
fi

echo "== [1/2] 真身构建 =="
g++ -std=c++17 -Wall -I application tools/msgpack_compat_check.cpp -o build/msgpack_compat_check
echo "== 真身运行（必须 PASS）=="
./build/msgpack_compat_check
rc=$?
[ "$rc" -ne 0 ] && RC=1

echo ""
echo "== [2/2] 阳性对照：write_str 退回 str8（必须 FAIL）=="
MUT_DIR="build/msgpack_mutated"
mkdir -p "$MUT_DIR/Core"
sed 's/put_u8(0xDA); put_be16((uint16_t)n); }/put_u8(0xD9); put_be16((uint16_t)n); }/' \
    application/Core/MsgPackCompat.h > "$MUT_DIR/Core/MsgPackCompat.h"

if cmp -s application/Core/MsgPackCompat.h "$MUT_DIR/Core/MsgPackCompat.h"; then
  echo "[BAD ] 变异未生效（锚点没匹配上）—— 阳性对照无效"
  RC=1
else
  g++ -std=c++17 -Wall -I "$MUT_DIR" -I application tools/msgpack_compat_check.cpp \
      -o build/msgpack_compat_check_mutated
  ./build/msgpack_compat_check_mutated > build/msgpack_mutated_out.txt 2>&1
  mrc=$?
  if [ "$mrc" -ne 0 ]; then
    echo "[ OK ] 变异体按预期失败 rc=$mrc"
  else
    echo "[BAD ] 变异体竟然通过了 —— 检查器恒真，本次结论不可信"
    RC=1
  fi
fi

echo ""
if [ "$RC" -eq 0 ]; then
  echo "RESULT: PASS (与真身逐字节一致 + 阳性对照生效)"
else
  echo "RESULT: FAIL"
fi
exit $RC
