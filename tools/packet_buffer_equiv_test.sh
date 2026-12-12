#!/usr/bin/env bash
# ============================================================================
#  packet_buffer_equiv_test.sh —— PacketBuffer 封段字节流测试（第 100 轮）
# ----------------------------------------------------------------------------
#  被测真身：application/Packets/PacketBuffer.h（驱动同源 include，非拷贝）
#  契约：封段后字节流 = 严格「varint 长度前缀 + 包体」，与写入内容逐字节一致
#
#  判据（只认退出码）：
#    1) 修复版 ⇒ exit 0（多段封存 / 跨段大包 / 残留活动段三情形都成立）
#    2) 阳性对照 ⇒ **非 0**（把 sealActiveLocked 的拷贝长度改成一半 ⇒ 字节流截断）
#       —— 证明驱动确实在校验封段内容，而不是只判「有没有段」。
#
#  ⚠ 变异体由真身源文件自动生成，且 `-I "$MUT_DIR"` 必须排在 `-I application`
#    之前，否则变异恒不生效、阳性对照恒过（假绿）。
# ============================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

MUT_DIR="$ROOT/build/_packet_buffer_mut"
SRC="$ROOT/application/Packets/PacketBuffer.h"
DRV="$ROOT/tools/packet_buffer_check.cpp"
OUT_OK="$ROOT/build/_packet_buffer_ok.exe"
OUT_MUT="$ROOT/build/_packet_buffer_mut.exe"

CXXFLAGS="-std=c++17 -w -O1"
LIBSRC="$ROOT/application/Crypto/BinaryWriter.cpp"   # PacketBuffer 的 varint 辅助实现

mkdir -p "$ROOT/build" || exit 1

echo "== [1/3] 编译修复版 =="
g++ $CXXFLAGS -I "$ROOT/application" "$DRV" "$LIBSRC" -o "$OUT_OK" \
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

echo "== [3/3] 阳性对照：封段拷贝长度减半，必须转红 =="
mkdir -p "$MUT_DIR" || exit 1
sed 's|std::make_shared<std::vector<uint8_t>>(m_buffer, m_buffer + m_writePos)|std::make_shared<std::vector<uint8_t>>(m_buffer, m_buffer + m_writePos / 2)|' \
    "$SRC" > "$MUT_DIR/PacketBuffer.h" || exit 1
if cmp -s "$SRC" "$MUT_DIR/PacketBuffer.h"; then
    echo "[FAIL] 变异未生效（sed 未改动真身源文件）"
    exit 1
fi
g++ $CXXFLAGS -I "$MUT_DIR" -I "$ROOT/application" "$DRV" "$LIBSRC" -o "$OUT_MUT" \
    || { echo "[FAIL] 变异版编译失败"; exit 1; }
"$OUT_MUT" >/dev/null 2>&1
rc_mut=$?
if [ "$rc_mut" -eq 0 ]; then
    echo "[FAIL] 变异版应转红（非 0），却 exit 0 —— 阳性对照未成立，本测试无检测力"
    exit 1
fi
echo "[ OK ] 变异转红（exit=$rc_mut）：封段拷贝长度减半"

echo
echo "PASS: PacketBuffer 封段字节流测试通过（修复版 0 / 阳性对照转红）"
