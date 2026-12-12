#!/usr/bin/env bash
# ============================================================================
#  text_packet_equiv_test —— TextPacket(9) 解析的「C++ 实现 × Python 真身」对照
# ============================================================================
#  被测：application/Packets/Text.cpp::Text::Deserializ
#  真身：E:/source_code/Vector_312/Launcher/Vector-Android-Launcher/source/proton.py
#        的 _on_text_packet（tools/_gen_text_packet_cases.py 用 AST 逐字抽取 + 桩注入
#        后真实执行；期望字段由真身产物给出）
#
#  三个判据（缺一不可）：
#    1) 真身（Python）产出的 8 字段行 与 C++ 侧输出**逐字节**一致；
#    2) 用例表规模达标（防「扫描面塌了」造成的假绿）；
#    3) 阳性对照：把真身 Text.cpp 复制一份**改坏**，同一驱动必须失败
#       —— 且必须先用 cmp 证明副本确与真身不同（否则替换没生效 = 假阳性对照）。
#
#  ⚠ 本对照的变异发生在**源文件级**（被测就是 .cpp 本身），不存在 #22 那种
#     「-I 顺序导致变异恒不生效」的坑；但仍保留 cmp 证明，避免 cp 失败被静默吞掉。
#
#  退出码：0 = 全部通过；1 = 有 FAIL。
# ============================================================================
set -u

ROOT="E:/source_code/Vector_312/Vector"
cd "$ROOT" || exit 1

PY="C:/Users/Admin/.workbuddy/binaries/python/versions/3.13.12/python.exe"
if [ ! -x "$PY" ]; then PY="python"; fi

INC=(-I application -I application/include/zlib-1.3.1 -I application/include/openssl_3.5.1)
CXXFLAGS=(-std=c++17 -O1 -Wno-register)
SUPPORT=(application/Crypto/BinaryReader.cpp application/Crypto/BinaryWriter.cpp)
DRV=tools/text_packet_equiv_check.cpp
OUT=build/text_equiv_check.exe

mkdir -p build

echo "== [1/4] 生成期望用例（真身 AST 抽取 + 桩注入） =="
if ! "$PY" tools/_gen_text_packet_cases.py > tools/_text_packet_cases.inc 2>build/_text_gen_err.txt; then
    echo "生成失败："; cat build/_text_gen_err.txt; exit 1
fi
cat build/_text_gen_err.txt

echo "== [2/4] 编译被测 =="
if ! g++ "${CXXFLAGS[@]}" "${INC[@]}" "$DRV" application/Packets/Text.cpp "${SUPPORT[@]}" -o "$OUT" 2>build/_text_build_err.txt; then
    echo "编译失败："; head -40 build/_text_build_err.txt; exit 1
fi

echo "== [3/4] 跑真身（被测） =="
"$OUT" > build/_text_equiv_real.txt 2>&1
REAL_EXIT=$?
tail -3 build/_text_equiv_real.txt
if [ $REAL_EXIT -ne 0 ]; then
    echo "真身未通过（exit=$REAL_EXIT）"; grep -A2 FAIL build/_text_equiv_real.txt | head -30; exit 1
fi

echo "== [4/4] 阳性对照：改坏副本，必须失败 =="
MUT_DIR=build/text_mutated
mkdir -p "$MUT_DIR/Packets"
cp application/Packets/Text.cpp "$MUT_DIR/Packets/Text.cpp"
# 变异：删掉 RAW(0)/TIP(5)/SYSTEM(6) 分支 —— 这三个类型的 message 将永远为空
sed -i 's/type == 0 || type == 5 || type == 6/type == 4242/' "$MUT_DIR/Packets/Text.cpp"
if cmp -s application/Packets/Text.cpp "$MUT_DIR/Packets/Text.cpp"; then
    echo "副本未发生变化，阳性对照无效"; exit 1
fi
echo "  副本与真身不同（cmp 已确认）"

if ! g++ "${CXXFLAGS[@]}" "${INC[@]}" "$DRV" "$MUT_DIR/Packets/Text.cpp" "${SUPPORT[@]}" \
        -o build/text_equiv_mut.exe 2>build/_text_mut_build_err.txt; then
    echo "变异编译失败："; head -30 build/_text_mut_build_err.txt; exit 1
fi
build/text_equiv_mut.exe > build/_text_equiv_mut.txt 2>&1
MUT_EXIT=$?
tail -3 build/_text_equiv_mut.txt
if [ $MUT_EXIT -eq 0 ]; then
    echo "阳性对照未失败 —— 变异未被检出，对照实验不成立"; exit 1
fi

echo "RESULT: PASS（真身 exit=0；阳性对照按预期失败 exit=$MUT_EXIT）"
exit 0
