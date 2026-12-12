#!/usr/bin/env bash
# ============================================================================
#  mcp_rpc_equiv_test —— RPC 分派 / 反作弊校验链的「C++ 实现 × Python 真身」对照
# ============================================================================
#  被测：application/Core/McpRpcLogic.h
#  真身：E:/source_code/Vector_312/Launcher/Vector-Android-Launcher/source/init.py
#        的 _on_rpc（tools/_gen_mcp_rpc_cases.py 用 AST 逐字抽取 + 注入桩后真实执行）
#
#  四条判据（缺一不可）：
#    1) 真身（Python）生成的期望字节 与 C++ 侧输出**逐字节**一致；
#    2) 用例表规模达标（防「扫描面塌了」造成的假绿）；
#    3) uid2id 实参**形状**与真身一致（真身 `engine.trigger("uid2id", resp[1][1])` 的实参
#       原样交给 handler；c_cmd_map ⇒ dict、c_cmd_scalar ⇒ str，都不是 list/tuple）；
#    4) 阳性对照 ×2：从真身 McpRpcLogic.h **自动生成**改坏副本，同一驱动必须失败
#       —— 且必须先用 cmp 证明副本确与真身不同（否则替换没生效 = 假阳性对照）。
#
#  ⚠ 变异体编译时 `-I <变异目录>` 必须排在 `-I application` **之前**，否则真身头
#     永远优先命中，变异从未生效、阳性对照「恒过」。这是第 88 轮踩过的坑。
#
#  退出码：0 = 全部通过；1 = 有 FAIL。
# ============================================================================
set -u

ROOT="E:/source_code/Vector_312/Vector"
cd "$ROOT" || exit 1

PY="C:/Users/Admin/.workbuddy/binaries/python/versions/3.13.12/python.exe"
if [ ! -x "$PY" ]; then PY="python"; fi

INC_COMMON=(-I application -I application/include/zlib-1.3.1 -I application/include/openssl_3.5.1)
CXXFLAGS_COMMON=(-std=c++17 -O1 -Wno-register)
LIBS=(-lz -lcrypto)

mkdir -p build

echo "== [1/6] 构建真身 rotor CLI（rotormodule.c 的逐字切片）=="
g++ "${CXXFLAGS_COMMON[@]}" tools/rotor_ref_cli.cpp -o build/rotor_ref_cli.exe || exit 1
if [ ! -f build/rotor_ref_cli.exe ]; then
  echo "rotor_ref_cli 构建失败"
  exit 1
fi

echo "== [2/6] 用 Python 真身生成期望用例 =="
"$PY" tools/_gen_mcp_rpc_cases.py > tools/_mcp_rpc_cases.inc || exit 1
# 规模地板：防「生成器塌了但退出码为 0」的假绿
if ! grep -q "struct RpcCase" tools/_mcp_rpc_cases.inc || ! grep -q "kRpcCaseCount" tools/_mcp_rpc_cases.inc; then
  echo "用例表结构不完整（缺 RpcCase / kRpcCaseCount）"
  exit 1
fi
CASE_N=$(grep -c '^    { "' tools/_mcp_rpc_cases.inc)
if [ "$CASE_N" -lt 20 ]; then
  echo "用例数过少：$CASE_N（期望 >= 20）"
  exit 1
fi
# uid2id 形状列必须有真身派生的非空值（防「整列空串」把形状断言悄悄废掉）
# ⚠ 末列必须是**非空**的小写标识（`"[a-z][a-z]*"`）：`c_cmd_malformed` 的末列是空串，
#   若写成 `"[a-z]*"` 会把它一并计入，地板形同虚设。
UID2ID_N=$(grep -c '^    { "c_cmd_[a-z]*", .*"[a-z][a-z]*" },$' tools/_mcp_rpc_cases.inc)
if [ "$UID2ID_N" -lt 2 ]; then
  echo "uid2id 形状派生不足：$UID2ID_N（期望 >= 2，即 c_cmd_map/c_cmd_scalar 都要有类型名）"
  exit 1
fi
echo "     用例数 = $CASE_N（其中 uid2id 形状用例 = $UID2ID_N）"

echo "== [3/6] 构建被测（真身 McpRpcLogic.h）=="
g++ "${CXXFLAGS_COMMON[@]}" "${INC_COMMON[@]}" -I tools tools/mcp_rpc_equiv_check.cpp \
    "${LIBS[@]}" -o build/mcp_rpc_equiv_check.exe || exit 1

echo "== [4/6] 真身跑 =="
./build/mcp_rpc_equiv_check.exe
REAL_RC=$?
if [ "$REAL_RC" -ne 0 ]; then
  echo "[FAIL] 真身跑未通过（exit=$REAL_RC）"
  exit 1
fi

echo "== [5/6] 阳性对照 1：hex 表大小写改坏，必须失败 =="
MUT_DIR=build/mcp_rpc_mutated
mkdir -p "$MUT_DIR/Core"
# 把 hex 表从「小写」改成「大写」：这会同时污染 md5 hexdigest（valM/raw/sign）、
# SetStartType 的 hex 回包与 game_info 的拼接内容 —— 线格式必然与真身不符。
sed 's/static const char kHex\[\] = "0123456789abcdef";/static const char kHex[] = "0123456789ABCDEF";/' \
    application/Core/McpRpcLogic.h > "$MUT_DIR/Core/McpRpcLogic.h"
if cmp -s application/Core/McpRpcLogic.h "$MUT_DIR/Core/McpRpcLogic.h"; then
  echo "阳性对照失效：变异副本与真身逐字节相同（替换未生效）"
  exit 1
fi
# ⚠ -I "$MUT_DIR" 必须在 -I application 之前
g++ "${CXXFLAGS_COMMON[@]}" -I "$MUT_DIR" "${INC_COMMON[@]}" -I tools \
    tools/mcp_rpc_equiv_check.cpp "${LIBS[@]}" -o build/mcp_rpc_equiv_check_mutated.exe || exit 1
./build/mcp_rpc_equiv_check_mutated.exe > /tmp/mcp_rpc_mut.log 2>&1
MUT_RC=$?
if [ "$MUT_RC" -eq 0 ]; then
  echo "阳性对照未被打掉（变异体仍通过）=> 检查器不可信，先修检查器"
  exit 1
fi

echo "== [6/6] 阳性对照 2：uid2id 载荷指向错误位置，形状断言必须转红 =="
# 变异：`plan.uid2id_arg = &resp.arr[1].arr[1]` -> `&resp.arr[1]`
# 期望类型 dict / str 会变成 list —— 线格式断言与本列无关，只有 uid2id 形状断言能抓到。
MUT_DIR2=build/mcp_rpc_mutated2
mkdir -p "$MUT_DIR2/Core"
sed 's/plan\.uid2id_arg = &resp\.arr\[1\]\.arr\[1\];/plan.uid2id_arg = \&resp.arr[1];/' \
    application/Core/McpRpcLogic.h > "$MUT_DIR2/Core/McpRpcLogic.h"
if cmp -s application/Core/McpRpcLogic.h "$MUT_DIR2/Core/McpRpcLogic.h"; then
  echo "阳性对照 2 失效：变异副本与真身逐字节相同（替换未生效）"
  exit 1
fi
# ⚠ -I "$MUT_DIR2" 同样必须在 -I application 之前
g++ "${CXXFLAGS_COMMON[@]}" -I "$MUT_DIR2" "${INC_COMMON[@]}" -I tools \
    tools/mcp_rpc_equiv_check.cpp "${LIBS[@]}" -o build/mcp_rpc_equiv_check_mutated2.exe || exit 1
./build/mcp_rpc_equiv_check_mutated2.exe > /tmp/mcp_rpc_mut2.log 2>&1
MUT2_RC=$?
if [ "$MUT2_RC" -eq 0 ]; then
  echo "阳性对照 2 未被打掉（变异体仍通过）=> uid2id 形状断言无检测力"
  exit 1
fi
# 必须确认转红的**就是形状断言本身**，而不是被别的断言连带打掉（否则等于没测到）
if ! grep -q "uid2id arg type exp=" /tmp/mcp_rpc_mut2.log; then
  echo "阳性对照 2 可疑：变异体确实失败了，但没有一条 uid2id 形状断言报错"
  echo "  ⇒ 形状断言可能未真正生效，检查器不可信"
  exit 1
fi
echo "     （确认：$(grep -c 'uid2id arg type exp=' /tmp/mcp_rpc_mut2.log) 条形状断言按预期转红）"

echo ""
echo "RESULT: PASS（真身 exit=0；阳性对照 1 exit=$MUT_RC；阳性对照 2 exit=$MUT2_RC）"
exit 0
