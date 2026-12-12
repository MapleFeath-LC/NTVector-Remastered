#!/bin/sh
# rotor_equiv_check 的编译+运行入口（参照 msgpack_depth_test.sh 模式）。
# 在 Linux / Termux / Git Bash 上直接：sh tools/rotor_equiv_test.sh
#
# 含【阳性对照】：从真身 Rotor.h 自动生成一份把 RTR_advance 的「进位回绕」
# 语义改错的副本，同驱动双跑 —— 副本必须失败。
set -u
cd "$(dirname "$0")/.."

mkdir -p build
RC=0

if [ ! -s tools/_rotor_ref.inc ]; then
  echo "== regenerating tools/_rotor_ref.inc =="
  if command -v python >/dev/null 2>&1; then
    python tools/_gen_rotor_ref.py > tools/_rotor_ref.inc 2>/dev/null || true
  fi
  if [ ! -s tools/_rotor_ref.inc ]; then
    echo "[BAD ] tools/_rotor_ref.inc missing and cannot be regenerated"
    exit 1
  fi
fi

# rotormodule.c（真身切片）仍用 register 存储类，C++17 下只是警告
# ⚠ 变体构建必须把 $MUT_DIR 排在 application 之前 —— 否则被测头仍取自真身，
#   阳性对照会「恒过」（本轮实测踩过：$CFLAGS 内嵌 -I application 导致变异无效）。
BASE="-std=c++17 -Wall -Wno-register"

echo "== [1/2] 真身构建 =="
g++ $BASE -I application tools/rotor_equiv_check.cpp -o build/rotor_equiv_check
echo "== 真身运行（必须 PASS）=="
./build/rotor_equiv_check
rc=$?
[ "$rc" -ne 0 ] && RC=1

echo ""
echo "== [2/2] 阳性对照：RTR_advance 回绕语义改错（必须 FAIL）=="
MUT_DIR="build/rotor_mutated"
mkdir -p "$MUT_DIR/Crypto"
# 唯一锚点：进位时 +1 的那一行。去掉 +1（改成保持原值）⇒ 转子推进序列错。
sed 's/positions_\[i + 1\] = (uint8_t)(1 + positions_\[i + 1\]);/positions_[i + 1] = (uint8_t)(positions_[i + 1]);/' \
    application/Crypto/Rotor.h > "$MUT_DIR/Crypto/Rotor.h"

if cmp -s application/Crypto/Rotor.h "$MUT_DIR/Crypto/Rotor.h"; then
  echo "[BAD ] 变异未生效（锚点没匹配上）—— 阳性对照无效"
  RC=1
else
  g++ $BASE -I "$MUT_DIR" -I application tools/rotor_equiv_check.cpp \
      -o build/rotor_equiv_check_mutated
  ./build/rotor_equiv_check_mutated > build/rotor_mutated_out.txt 2>&1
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
