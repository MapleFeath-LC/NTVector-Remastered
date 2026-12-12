#!/usr/bin/env bash
# M48「方块 NBT 写入器」对照实验驱动（第 74 轮）。
#
# 两段：
#   A. real        —— 直接编真身，工具链与本机 g++ 13.2.0 一致（同 tools/syntax_check.sh 口径）。
#   B. 阳性对照     —— 用本脚本**从真身源文件**生成 6 个「缺陷副本」，同一驱动程序双跑。
#                      副本的字符串替换都是**最小且断言过的**（生成器里 count 必须为 1，
#                      否则替换没生效 ⇒ 实验无效，脚本直接报 FAIL 退出）。
#                      每个副本都必须让驱动**真的退出码 1**，否则说明测试没牙齿（假绿）。
#
#   变异 A（306 包头）：WriteVarUInt32(IDPlayerToggleCrafterSlotRequest) -> WriteUInt8(...)
#      —— 306 > 127，写单字节 0x32(=50) 会与 ContainerSetSlot 撞号。期望 T3.1/T3.2 失败。
#   变异 B（306 坐标）：WriteInt32 ×3 -> WriteVarInt32 ×3
#      —— 306 是工程里少见的**定长**坐标包；改 varint 后整数仍能解出来，但 -5 会变 2 字节、
#         100 会变 2 字节 ⇒ 后续 slot/disabled 全部错位。期望 T3.3 失败。
#   变异 C（125 次序）：Page / PageCount 对调
#      —— 期望 T2.2 失败。
#   变异 D（90 字段）：删掉 WriteStringUTF(FilteredStructureName)
#      —— 1.21 起必需，漏写整包错位。期望 T4.3/T4.4 失败。
#   变异 E（56 根名）：NBT 根名由空串改成 "CommandBlock"
#      —— 上报形态必须空根名。期望 T1.6 失败。
#   变异 F（NBT 定型）：BlockNbtBuilder 的 FT::Short 分支改写成 FromInt
#      —— disabled_slots 是 Short 位掩码，写成 Int 会让服务端按错位宽读。
#         期望 T5.3 失败。
#
# ⚠ 第 74 轮提速改造（用户 2026-10-01：「每次验证耗费大量时间」；全量 67s → ~15s）：
#   ① **对象级增量缓存**：每个 .cpp 单独编成 .o，按 mtime 复用 ⇒ 改一个文件只重编那一个。
#      缓存目录名带「编译标志签名」，标志一变自动换新目录（旧目录保留 —— 本环境禁删除动作）。
#   ② **并行编译**：全部 `-c` 一次并行发出去，再统一链接。
#   ③ ⚠⚠ **热循环里禁用外部小工具**：`basename` 在 Git Bash（Windows）上每次 fork+exec ≈ **0.3s**，
#      98 次调用实测 **30.0s** —— 是原来 53s 里的最大单项。一律改 bash 内建参数展开
#      `${p##*/}` / `${p%.cpp}`。
#   ④ **变异生成合并为一次 python 调用**（原来 6 次 × 0.69s 启动开销）。
#   ⑤ **变异副本按内容写**：内容未变则不重写文件 ⇒ 副本 .o 缓存命中。
#
# 用法：bash tools/block_nbt_test.sh
# 退出码：0 = real 全过且 6 个变异全部按预期失败；否则 1。
set -u

ROOT="E:/source_code/Vector_312/Vector"
GXX="${GXX:-/d/sbp/c/bin/g++}"
PY="${PY:-python}"

CRAFTER="$ROOT/application/Packets/PlayerToggleCrafterSlotRequest.cpp"
LECTERN="$ROOT/application/Packets/LecternUpdate.cpp"
STRUCTBLK="$ROOT/application/Packets/StructureBlockUpdate.cpp"
BLOCKACT="$ROOT/application/Packets/BlockActorData.cpp"
BUILDER="$ROOT/application/Packets/BlockNbtBuilder.cpp"

# 工程源码清单（与 tools/CMakeLists.txt 的 block_nbt_test 目标保持同一套；
# 改任一处必须同步另一处）。
COMMON=(
  "$ROOT/application/Packets/PacketBase.cpp"
  "$ROOT/application/Crypto/BinaryReader.cpp"
  "$ROOT/application/Crypto/BinaryWriter.cpp"
  "$ROOT/application/NBT/NbtIo.cpp"
  "$ROOT/application/NBT/Tag.cpp"
  "$ROOT/application/Packets/BlockActorData.cpp"
  "$ROOT/application/Packets/LecternUpdate.cpp"
  "$ROOT/application/Packets/PlayerToggleCrafterSlotRequest.cpp"
  "$ROOT/application/Packets/StructureBlockUpdate.cpp"
  "$ROOT/application/Packets/BlockNbtBuilder.cpp"
  "$ROOT/third_party/jsoncpp/src/lib_json/json_reader.cpp"
  "$ROOT/third_party/jsoncpp/src/lib_json/json_value.cpp"
  "$ROOT/third_party/jsoncpp/src/lib_json/json_writer.cpp"
)

# ⚠ 变异副本被放到缓存目录（不在工程目录内）⇒ 它自身的 `#include "ProtocolWrite.h"`
#   这类**同目录**相对包含会失效（includer-dir 变成缓存目录）。必须把工程各子目录
#   显式进 -I（与 application.vcxproj 的 INCLUDE 口径一致）。
CFLAGS=(-std=c++20 -O0)
INC=(-I "$ROOT/application" -I "$ROOT/application/Packets"
     -I "$ROOT/application/NBT" -I "$ROOT/application/Crypto"
     -I "$ROOT/third_party/jsoncpp/include")

# ---- 对象缓存 ---------------------------------------------------------------
# 标志签名进目录名 ⇒ 编译参数一变自动换新目录（不做删除，符合本环境禁删约定）。
SIG=$( { printf '%s\n' "${CFLAGS[@]}"; printf '%s\n' "${INC[@]}"; } | md5sum | cut -c1-8 )
CACHE="${TMPDIR:-/tmp}/block_nbt_cache"
OBJD="$CACHE/obj_$SIG"
MUTD="$CACHE/mut"
mkdir -p "$OBJD" "$MUTD"

# 临时目录：与 tools/structure_nbt_test.sh 同一约定 ——
#   ① 用 POSIX 形式（TMPDIR=/tmp）而非 Windows 盘符路径；
#   ② **脚本内不做任何删除**：本环境的 safe-delete 钩子会拒收删除动作，且 `rm -f` 的
#      glob 落在带盘符路径上会让整个 shell 被 SIGTERM（把已跑到的结论行污染成 rc=1）。
#      目录按 PID 隔离（只放 exe 与输出 txt），跑完留着即可。
TMPD="${TMPDIR:-/tmp}/block_nbt_$$"
mkdir -p "$TMPD"

rcAll=0
OBJS=()

# 并行编译（未变化则复用 .o）。$@ = 源文件列表；对象路径列表写入全局 OBJS。
# 先编到 `.o.tmp` 再 mv 到位 ⇒ 编译失败绝不留下半个 .o 骗过下次的 mtime 检查。
# ⚠ 循环体内**只用 bash 内建**（`${src##*/}` 取代 `basename`）—— 见文件头 ③。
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

# $1=tag  $2=exe  $3=被替换的文件（可为空）  $4=替换成什么（可为空）
build_run() {
  local tag="$1" exe="$2" ovr="$3" orig="$4"
  local srcs=() s
  srcs+=("$ROOT/tools/block_nbt_test.cpp")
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

# 一次 python 调用生成全部 6 个变异副本（原来每个一次 ⇒ 6×0.69s 启动开销）。
# 内容未变就不重写文件（保住 mtime ⇒ 副本 .o 缓存命中）。锚点 count != 1 即报错退出。
gen_muts() {
  "$PY" - "$MUTD" "$CRAFTER" "$LECTERN" "$STRUCTBLK" "$BLOCKACT" "$BUILDER" <<'PYEOF'
import io, sys
dst_dir, CRAFTER, LECTERN, STRUCTBLK, BLOCKACT, BUILDER = sys.argv[1:7]

MUTS = [
    ("A", CRAFTER,
     "    bw.WriteVarUInt32(IDPlayerToggleCrafterSlotRequest);",
     "    bw.WriteUInt8(IDPlayerToggleCrafterSlotRequest);"),
    ("B", CRAFTER,
     "    bw.WriteInt32(PosX);\n    bw.WriteInt32(PosY);\n    bw.WriteInt32(PosZ);",
     "    bw.WriteVarInt32(PosX);\n    bw.WriteVarInt32(PosY);\n    bw.WriteVarInt32(PosZ);"),
    ("C", LECTERN,
     "    bw.WriteUInt8(Page);\n    bw.WriteUInt8(PageCount);",
     "    bw.WriteUInt8(PageCount);\n    bw.WriteUInt8(Page);"),
    ("D", STRUCTBLK,
     "    bw.WriteStringUTF(FilteredStructureName);",
     "    // [阳性对照注入] 漏写 1.21 新增的 filtered_structure_name"),
    ("E", BLOCKACT,
     "nbt::Write(NBT, std::string{}, nbt::Encoding::NetworkLittleEndian)",
     "nbt::Write(NBT, std::string(\"CommandBlock\"), nbt::Encoding::NetworkLittleEndian)"),
    ("F", BUILDER,
     "        case FT::Short: out = nbt::Tag::FromShort(static_cast<int16_t>(i)); return true;",
     "        case FT::Short: out = nbt::Tag::FromInt(static_cast<int32_t>(i)); return true;"),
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
    if cur != out:                     # 内容一致就不动 mtime ⇒ 复用已有 .o
        io.open(dst, "w", encoding="utf-8").write(out)
sys.exit(bad)
PYEOF
}

expect_fail() {   # $1=变异名  $2=真身文件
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
echo "=== B. 阳性对照（从真身生成的缺陷副本必须失败）==="
if ! gen_muts; then
  echo "  ==> 变异副本生成失败（锚点漂移 = 真身代码已改，须同步更新本脚本的锚点）"
  exit 1
fi

expect_fail A "$CRAFTER"
expect_fail B "$CRAFTER"
expect_fail C "$LECTERN"
expect_fail D "$STRUCTBLK"
expect_fail E "$BLOCKACT"
expect_fail F "$BUILDER"

echo ""
if [ "$rcAll" -eq 0 ]; then
  echo "结论：real [ OK ] $nOK / [FAIL] 0；6 个阳性对照全部按预期失败。"
else
  echo "结论：实验无效或测试无牙齿（rcAll=$rcAll）。"
fi
exit $rcAll
