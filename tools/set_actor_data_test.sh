#!/usr/bin/env bash
# SetActorData(39) 编解码对照实验驱动。
#
# 两段：
#   A. real    —— 直接编真身（工具链与 tools/block_nbt_test.sh 同一口径：g++ -std=c++20 -O0）。
#   B. 阳性对照 —— 从真身源文件自动生成 2 个「缺陷副本」，同一驱动双跑；
#                  每个副本都必须让驱动**真的退出码 1**，否则说明测试没牙齿（假绿）。
#
#   变异 A（zigzag 退化）：Int64 元数据改按纯 LEB128 解码
#      —— flags 的 zigzag(1<<1)=4 会被读成 4 ⇒ 置位的是 Riding(bit2) 而不是 Sneaking(bit1)。
#         期望 T1.4 / T2.5 / T4.1 失败。
#   变异 B（Int16 少读一字节）：Int16 元数据只读 u8
#      —— 少吞一字节 ⇒ 后面 scale(float) / compound 全部错位。期望 T1.7 / T1.8 / T2.6 失败。
#
# 用法：bash tools/set_actor_data_test.sh
# 退出码：0 = real 全过且 2 个变异全部按预期失败；否则 1。
set -u

ROOT="E:/source_code/Vector_312/Vector"
GXX="${GXX:-/d/sbp/c/bin/g++}"
PY="${PY:-python}"

SAD="$ROOT/application/Packets/SetActorData.cpp"

COMMON=(
  "$ROOT/application/Packets/SetActorData.cpp"
  "$ROOT/application/Packets/PacketBase.cpp"
  "$ROOT/application/Crypto/BinaryReader.cpp"
  "$ROOT/application/Crypto/BinaryWriter.cpp"
  "$ROOT/application/NBT/NbtIo.cpp"
  "$ROOT/application/NBT/Tag.cpp"
  "$ROOT/third_party/jsoncpp/src/lib_json/json_reader.cpp"
  "$ROOT/third_party/jsoncpp/src/lib_json/json_value.cpp"
  "$ROOT/third_party/jsoncpp/src/lib_json/json_writer.cpp"
)

CFLAGS=(-std=c++20 -O0)
INC=(-I "$ROOT/application" -I "$ROOT/application/Packets"
     -I "$ROOT/application/NBT" -I "$ROOT/application/Crypto"
     -I "$ROOT/third_party/jsoncpp/include")

SIG=$( { printf '%s\n' "${CFLAGS[@]}"; printf '%s\n' "${INC[@]}"; } | md5sum | cut -c1-8 )
CACHE="${TMPDIR:-/tmp}/set_actor_data_cache"
OBJD="$CACHE/obj_$SIG"
MUTD="$CACHE/mut"
TMPD="${TMPDIR:-/tmp}/set_actor_data_$$"
mkdir -p "$OBJD" "$MUTD" "$TMPD"

OBJS=()
compile_all() {
  OBJS=()
  local src base obj pids=() failed=0 p
  for src in "$@"; do
    base="${src##*/}"; base="${base%.cpp}"
    obj="$OBJD/${base}.o"
    OBJS+=("$obj")
    if [ -s "$obj" ] && [ "$obj" -nt "$src" ]; then continue; fi
    ( if "$GXX" "${CFLAGS[@]}" "${INC[@]}" -c "$src" -o "$obj.tmp$$" \
           > "$OBJD/${base}.build.txt" 2>&1; then
        mv "$obj.tmp$$" "$obj"
      else
        mv "$obj.tmp$$" "$obj.bad$$" 2>/dev/null
        exit 1
      fi ) &
    pids+=($!)
  done
  for p in ${pids[@]+"${pids[@]}"}; do wait "$p" || failed=1; done
  return $failed
}

# $1=tag  $2=exe  $3=替换后的文件（可空）  $4=被替换的真身文件（可空）
build_run() {
  local tag="$1" exe="$2" ovr="$3" orig="$4"
  local srcs=() s
  srcs+=("$ROOT/tools/set_actor_data_test.cpp")
  for s in "${COMMON[@]}"; do
    if [ -n "$orig" ] && [ "$s" = "$orig" ]; then srcs+=("$ovr"); else srcs+=("$s"); fi
  done
  if ! compile_all "${srcs[@]}"; then
    echo "  [$tag] 编译失败"
    local o ob
    for o in "${OBJS[@]}"; do
      if [ ! -s "$o" ]; then
        ob="${o##*/}"; ob="${ob%.o}"
        echo "    缺对象 ${ob}.o："
        head -20 "$OBJD/${ob}.build.txt" 2>/dev/null | sed 's/^/      /'
      fi
    done
    return 2
  fi
  if ! "$GXX" "${OBJS[@]}" -o "$exe" > "$exe.build.txt" 2>&1; then
    echo "  [$tag] 链接失败（见 $exe.build.txt）"
    head -20 "$exe.build.txt"
    return 2
  fi
  "$exe" > "$exe.txt" 2>&1
  return $?
}

gen_muts() {
  "$PY" - "$MUTD" "$SAD" <<'PYEOF'
import io, sys
dst_dir, SAD = sys.argv[1:3]

MUTS = [
    ("A", SAD,
     "            val.i = SubChunkClient::zigzagv(raw);",
     "            val.i = static_cast<int64_t>(raw);"),
    ("B", SAD,
     "            val.i = static_cast<int64_t>(static_cast<int16_t>(static_cast<uint16_t>(r.u8() | (r.u8() << 8))));",
     "            val.i = static_cast<int64_t>(static_cast<int16_t>(static_cast<uint16_t>(r.u8())));"),
]

bad = 0
for tag, src_path, old, new in MUTS:
    s = io.open(src_path, encoding="utf-8").read()
    n = s.count(old)
    if n != 1:
        print("  [%s] 锚点不唯一或不存在（count=%d）" % (tag, n))
        bad = 1
        continue
    out = s.replace(old, new)
    dst = "%s/mut_%s.cpp" % (dst_dir, tag)
    try:
        cur = io.open(dst, encoding="utf-8").read()
    except Exception:
        cur = None
    if cur != out:
        io.open(dst, "w", encoding="utf-8").write(out)
sys.exit(bad)
PYEOF
}

rcAll=0
expect_fail() {
  local tag="$1" orig="$2" mut="$MUTD/mut_$1.cpp" rc
  if [ ! -f "$mut" ]; then echo "  [$tag] 生成失败"; rcAll=1; return; fi
  build_run "$tag" "$TMPD/$tag.exe" "$mut" "$orig"
  rc=$?
  local nf
  nf=$(grep -c '^\[FAIL\]' "$TMPD/$tag.exe.txt" 2>/dev/null || echo 0)
  echo "  [$tag] rc=$rc / [FAIL] 行数=$nf"
  grep '^\[FAIL\]' "$TMPD/$tag.exe.txt" 2>/dev/null | head -3 | sed 's/^/      /'
  if [ "$rc" -eq 0 ]; then
    echo "      ==> 该变异**没有被测试发现**（测试无牙齿）"
    rcAll=1
  elif [ "$rc" -ne 1 ]; then
    echo "      ==> 非预期退出码（期望 1 = 测试跑起来且报错）"
    rcAll=1
  fi
}

echo "=== A. real（真身）==="
build_run real "$TMPD/real.exe" "" ""
rcReal=$?
tail -2 "$TMPD/real.exe.txt"
nOK=$(grep -c '^\[ OK \]' "$TMPD/real.exe.txt")
nFail=$(grep -c '^\[FAIL\]' "$TMPD/real.exe.txt")
echo "  real: [ OK ] $nOK / [FAIL] $nFail / rc=$rcReal"
if [ "$rcReal" -ne 0 ] || [ "$nFail" -ne 0 ]; then
  echo "  ==> real 未全过，后续阳性对照无意义"
  exit 1
fi

echo ""
echo "=== B. 阳性对照（缺陷副本必须失败）==="
if ! gen_muts; then
  echo "  ==> 变异副本生成失败（锚点漂移 = 真身代码已改，须同步更新本脚本的锚点）"
  exit 1
fi
expect_fail A "$SAD"
expect_fail B "$SAD"

echo ""
if [ "$rcAll" -eq 0 ]; then
  echo "结论：real [ OK ] $nOK / [FAIL] 0；2 个阳性对照全部按预期失败。"
else
  echo "结论：实验无效或测试无牙齿（rcAll=$rcAll）。"
fi
exit $rcAll
