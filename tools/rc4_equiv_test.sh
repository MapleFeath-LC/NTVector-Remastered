#!/bin/sh
# rc4_equiv_check 的编译+运行入口（参照 msgpack_depth_test.sh 模式）。
# 在 Linux / Termux / Git Bash 上直接：sh tools/rc4_equiv_test.sh
#
# 本脚本含【阳性对照】：从真身 RC4.h 自动生成一份故意改坏的副本，同驱动双跑。
# 副本必须失败（且输出必须与真身不同），否则说明检查器恒真、本次结论无效。
set -u
cd "$(dirname "$0")/.."

mkdir -p build

RC=0

# ---- 期望值表缺失时尝试重建（真身在工程外，可能不在本机）----
if [ ! -s tools/_rc4_vectors.inc ]; then
  echo "== regenerating tools/_rc4_vectors.inc =="
  if command -v python >/dev/null 2>&1; then
    python tools/_gen_rc4_vectors.py > tools/_rc4_vectors.inc 2>/dev/null || true
  fi
  if [ ! -s tools/_rc4_vectors.inc ]; then
    echo "[BAD ] tools/_rc4_vectors.inc missing and cannot be regenerated"
    exit 1
  fi
fi

echo "== [1/2] 真身构建 =="
g++ -std=c++17 -Wall -I application tools/rc4_equiv_check.cpp -o build/rc4_equiv_check
echo "== 真身运行（必须 PASS）=="
./build/rc4_equiv_check
rc=$?
[ "$rc" -ne 0 ] && RC=1

echo ""
echo "== [2/2] 阳性对照：故意改坏的副本（必须 FAIL）=="
# 唯一锚点：KSA 之前的恒等初始化。把它改成 i^1 ⇒ S 表初值错 ⇒ 所有向量必错。
MUT_DIR="build/rc4_mutated"
mkdir -p "$MUT_DIR/Crypto"
sed 's/S_\[i\] = (uint8_t)i;/S_[i] = (uint8_t)(i ^ 1);/' \
    application/Crypto/RC4.h > "$MUT_DIR/Crypto/RC4.h"

if cmp -s application/Crypto/RC4.h "$MUT_DIR/Crypto/RC4.h"; then
  echo "[BAD ] 变异未生效（锚点没匹配上）—— 阳性对照无效"
  RC=1
else
  g++ -std=c++17 -Wall -I "$MUT_DIR" -I application tools/rc4_equiv_check.cpp \
      -o build/rc4_equiv_check_mutated
  ./build/rc4_equiv_check_mutated > build/rc4_mutated_out.txt 2>&1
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
  echo "RESULT: PASS (真身一致 + 阳性对照生效)"
else
  echo "RESULT: FAIL"
fi
exit $RC
