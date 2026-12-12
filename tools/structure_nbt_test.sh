#!/usr/bin/env bash
# M47 结构请求(132/133) 对照实验驱动（第 73 轮）。
#
# 两段：
#   A. real        —— 直接编真身，工具链与 tools/syntax_check.sh 一致（g++ 13.2.0）。
#   B. 阳性对照     —— 用本脚本**从真身源文件**生成 3 个「缺陷副本」，同一驱动程序双跑。
#                      副本的字符串替换都是**最小且断言过的**（脚本里 assertion 计数必须为 1，
#                      否则替换没生效 ⇒ 实验无效，脚本直接报 FAIL 退出）。
#                      每个副本都必须**真的失败**，否则说明测试没牙齿（假绿）。
#
#   变异 A（132 包头）：WriteVarUInt32(IDStructureTemplateDataRequest) -> WriteUInt8(...)
#      —— 这就是本轮实际撞出来的缺陷形态：132 > 127，写单字节 0x84 时最高位被当「继续位」，
#         服务端会去读不存在的第二字节。期望测试在「包头恰好占 2 字节」/「独立解码器读出 132」处失败。
#   变异 B（坐标来源）：把「用下标反推坐标」改成「采信 block_entity_data 的 x/y/z」
#      —— 这就是 neomega 的选择，也是本实现**有意偏离**的那一处。测试数据里的 x/y/z 是 999，
#         期望测试在「下标 1 的方块实体落在 (100,64,-19)」处失败。
#   变异 C（133 切段）：nbtLen = avail - 1 -> avail（把 response_type 也吃进 NBT）
#      —— 期望测试在「response_type 取自最后一字节」处失败。
#
# 用法：bash tools/structure_nbt_test.sh
# 退出码：0 = real 全过且 3 个变异全部按预期失败；否则 1。
set -u

ROOT="E:/source_code/Vector_312/Vector"
GXX="${GXX:-/d/sbp/c/bin/g++}"
PY="${PY:-python}"

REQ="$ROOT/application/Packets/StructureTemplateDataRequest.cpp"
RESP="$ROOT/application/Packets/StructureTemplateDataResponse.cpp"

# 工程源码清单（与 tools/CMakeLists.txt 的 structure_nbt_test 目标保持同一套；
# 改任一处必须同步另一处）。
COMMON=(
  "$ROOT/application/Packets/PacketBase.cpp"
  "$ROOT/application/Crypto/BinaryReader.cpp"
  "$ROOT/application/Crypto/BinaryWriter.cpp"
  "$ROOT/application/NBT/NbtIo.cpp"
  "$ROOT/application/NBT/Tag.cpp"
)

# 临时目录：与其它 tools/*.sh 同一约定 ——
#   ① 用 POSIX 形式（TMPDIR=/tmp）而非 Windows 盘符路径；
#   ② **脚本内不做任何删除**：本环境的 safe-delete 钩子会拒收删除动作，且 `rm -f` 的
#      glob 落在带盘符路径上会让整个 shell 被 SIGTERM 掉（实测：加了 trap+rm 后脚本
#      虽已跑到「结论」行，退出码仍变成 1/SIGTERM）。目录按 PID 隔离，跑完留着即可。
TMPD="${TMPDIR:-/tmp}/structure_nbt_$$"
mkdir -p "$TMPD"

rcAll=0

build_run() {   # $1=tag  $2=req.cpp  $3=resp.cpp  $4=exe  输出落 $4.txt，回显退出码
  local tag="$1" reqc="$2" respc="$3" exe="$4"
  if ! "$GXX" -std=c++20 -I "$ROOT/application" -O0 \
        "$ROOT/tools/structure_nbt_test.cpp" "$reqc" "$respc" "${COMMON[@]}" \
        -o "$exe" > "$exe.build.txt" 2>&1; then
    echo "  [$tag] 编译失败（见 $exe.build.txt）"
    head -20 "$exe.build.txt"
    return 2
  fi
  "$exe" > "$exe.txt" 2>&1
  return $?
}

echo "=== A. real（真身）==="
build_run real "$REQ" "$RESP" "$TMPD/real.exe"
rcReal=$?
tail -3 "$TMPD/real.exe.txt"
nOK=$(grep -c '^\[ OK \]' "$TMPD/real.exe.txt")
nFail=$(grep -c '^\[FAIL\]' "$TMPD/real.exe.txt")
echo "  real: [ OK ] $nOK / [FAIL] $nFail / rc=$rcReal"
if [ "$rcReal" -ne 0 ] || [ "$nFail" -ne 0 ]; then
  echo "  ==> real 未全过，后续阳性对照无意义"
  exit 1
fi

echo ""
echo "=== B. 阳性对照（从真身生成的缺陷副本必须失败）==="

# ---- 变异 A ----
"$PY" - "$REQ" "$TMPD/mutA_StructureTemplateDataRequest.cpp" <<'PYEOF'
import io, sys
src_path, dst_path = sys.argv[1], sys.argv[2]
s = io.open(src_path, encoding="utf-8").read()
old = "bw.WriteVarUInt32(IDStructureTemplateDataRequest);"
assert s.count(old) == 1, "变异 A 的锚点不唯一或不存在（count=%d）" % s.count(old)
s = s.replace(old, "bw.WriteUInt8(IDStructureTemplateDataRequest);")
io.open(dst_path, "w", encoding="utf-8").write(s)
PYEOF
if [ $? -ne 0 ]; then echo "  [变异A] 生成失败"; rcAll=1; else
  build_run 变异A "$TMPD/mutA_StructureTemplateDataRequest.cpp" "$RESP" "$TMPD/mutA.exe"
  rcA=$?
  echo "  变异A rc=$rcA / FAIL 行数=$(grep -c '^\[FAIL\]' "$TMPD/mutA.exe.txt")"
  grep '^\[FAIL\]' "$TMPD/mutA.exe.txt" | head -4 | sed 's/^/    /'
  if [ "$rcA" -eq 0 ]; then echo "  ==> 变异A **没有**被测试发现（测试无牙齿）"; rcAll=1; fi
fi

# ---- 变异 B ----
"$PY" - "$RESP" "$TMPD/mutB_StructureTemplateDataResponse.cpp" <<'PYEOF'
import io, sys
src_path, dst_path = sys.argv[1], sys.argv[2]
s = io.open(src_path, encoding="utf-8").read()
old = "            be.x = ax; be.y = ay; be.z = az;"
assert s.count(old) == 1, "变异 B 的锚点不唯一或不存在（count=%d）" % s.count(old)
inject = (
    "            // [阳性对照注入] 采信 block_entity_data 的 x/y/z（本实现有意不这么做）\n"
    "            if (const nbt::Tag* q = bed->find(\"x\"); q && q->is(nbt::Type::Int)) ax = *q->getIf<int32_t>();\n"
    "            if (const nbt::Tag* q = bed->find(\"y\"); q && q->is(nbt::Type::Int)) ay = *q->getIf<int32_t>();\n"
    "            if (const nbt::Tag* q = bed->find(\"z\"); q && q->is(nbt::Type::Int)) az = *q->getIf<int32_t>();\n"
    "            be.x = ax; be.y = ay; be.z = az;"
)
s = s.replace(old, inject)
io.open(dst_path, "w", encoding="utf-8").write(s)
PYEOF
if [ $? -ne 0 ]; then echo "  [变异B] 生成失败"; rcAll=1; else
  build_run 变异B "$REQ" "$TMPD/mutB_StructureTemplateDataResponse.cpp" "$TMPD/mutB.exe"
  rcB=$?
  echo "  变异B rc=$rcB / FAIL 行数=$(grep -c '^\[FAIL\]' "$TMPD/mutB.exe.txt")"
  grep '^\[FAIL\]' "$TMPD/mutB.exe.txt" | head -4 | sed 's/^/    /'
  if [ "$rcB" -eq 0 ]; then echo "  ==> 变异B **没有**被测试发现（测试无牙齿）"; rcAll=1; fi
fi

# ---- 变异 C ----
"$PY" - "$RESP" "$TMPD/mutC_StructureTemplateDataResponse.cpp" <<'PYEOF'
import io, sys
src_path, dst_path = sys.argv[1], sys.argv[2]
s = io.open(src_path, encoding="utf-8").read()
old = "            const size_t nbtLen = avail - 1;   // 末字节是 response_type，不属于 NBT"
assert s.count(old) == 1, "变异 C 的锚点不唯一或不存在（count=%d）" % s.count(old)
s = s.replace(old, "            const size_t nbtLen = avail;   // [阳性对照注入] 连 response_type 一起吃")
io.open(dst_path, "w", encoding="utf-8").write(s)
PYEOF
if [ $? -ne 0 ]; then echo "  [变异C] 生成失败"; rcAll=1; else
  build_run 变异C "$REQ" "$TMPD/mutC_StructureTemplateDataResponse.cpp" "$TMPD/mutC.exe"
  rcC=$?
  echo "  变异C rc=$rcC / FAIL 行数=$(grep -c '^\[FAIL\]' "$TMPD/mutC.exe.txt")"
  grep '^\[FAIL\]' "$TMPD/mutC.exe.txt" | head -4 | sed 's/^/    /'
  if [ "$rcC" -eq 0 ]; then echo "  ==> 变异C **没有**被测试发现（测试无牙齿）"; rcAll=1; fi
fi

echo ""
if [ "$rcAll" -eq 0 ]; then
  echo "结论：real [ OK ] $nOK / [FAIL] 0；3 个阳性对照全部按预期失败。"
else
  echo "结论：实验无效或测试无牙齿（rcAll=$rcAll）。"
fi
exit $rcAll
