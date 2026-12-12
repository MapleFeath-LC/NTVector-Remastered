#!/usr/bin/env bash
# pkt.unpack 's' 分支边界检查 —— 修复前/后对照实验的编译+运行入口。
#
# 做法：
#   1) 编译「真身」application/Packets/pkt_module.cpp + 驱动程序，得到 test_new.exe
#   2) 从同一份真身源文件生成「修复前形态」副本（只把 64 位域比较还原成 int 域，
#      模块改名 pktold），编译得到 test_old.exe
#   3) 先跑 new（必须 rc=0 且 4 条断言全 PASS），再跑 old（必须崩溃 / ASAN 报错）
#
# 判定：new rc=0 且无 [FAIL]；old rc!=0（或输出含 AddressSanitizer / 访问冲突）。
#
# 用法：bash tools/pkt_unpack_bounds_test.sh
#
# 环境注意（本机）：
#   - vcvars64.bat 的 reg.exe 被安全策略拦，故手工拼 INCLUDE/LIB
#   - /utf-8 必需（源码含中文注释）
#   - MSVC ASAN 需要 clang_rt.asan_dynamic-x86_64.dll 在 PATH 上（在 MSVC bin 目录里）
#   - 嵌入式 CPython 需要 python312.dll 在 PATH 上

set -u
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL="*"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
APP="$ROOT/application"
DRIVER="$HERE/pkt_unpack_bounds_test.cpp"
PYROOT="C:/Users/Admin/AppData/Local/Programs/Python/Python312"

OUT_DIR="${TMPDIR:-/tmp}/pkt_unpack_bounds_$$"
mkdir -p "$OUT_DIR"

# ---- 定位 MSVC ----
VCROOT=""
for c in "/c/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC" \
         "/c/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/MSVC" \
         "/c/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/MSVC" \
         "/c/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC"; do
    [ -d "$c" ] && { VCROOT="$c"; break; }
done
if [ -z "$VCROOT" ]; then
    echo "[SKIP] 未找到 MSVC 工具链（本实验需要 MSVC + ASAN；Linux 下可手工用 clang -fsanitize=address 复现）"
    exit 0
fi
VER="$(ls "$VCROOT" | sort -V | tail -1)"
VCDIR="$VCROOT/$VER"
CL="$VCDIR/bin/Hostx64/x64/cl.exe"
[ -f "$CL" ] || { echo "[SKIP] 无 cl.exe: $CL"; exit 0; }

SDKINC=""
for c in "/c/Program Files (x86)/Windows Kits/10/Include" "/c/Program Files/Windows Kits/10/Include"; do
    [ -d "$c" ] && { SDKINC="$c"; break; }
done
[ -n "$SDKINC" ] || { echo "[SKIP] 未找到 Windows SDK"; exit 0; }
SDKVER="$(ls "$SDKINC" | sort -V | tail -1)"
SDKLIB=""
for c in "/c/Program Files (x86)/Windows Kits/10/Lib/$SDKVER" "/c/Program Files/Windows Kits/10/Lib/$SDKVER"; do
    [ -d "$c" ] && { SDKLIB="$c"; break; }
done
[ -n "$SDKLIB" ] || { echo "[SKIP] 未找到 SDK Lib"; exit 0; }

[ -f "$PYROOT/include/Python.h" ] || { echo "[SKIP] 未找到 CPython 头: $PYROOT/include/Python.h"; exit 0; }
[ -f "$PYROOT/libs/python312.lib" ] || { echo "[SKIP] 未找到 python312.lib"; exit 0; }

W_VCDIR="$(cygpath -w "$VCDIR")"
W_SDKINC="$(cygpath -w "$SDKINC/$SDKVER")"
W_PYINC="$(cygpath -w "$PYROOT/include")"
W_PYLIB="$(cygpath -w "$PYROOT/libs")"
W_APP="$(cygpath -w "$APP")"
# ⚠ INCLUDE 全部用 Windows 形式：混用 MSYS 形式（/e/...）会让 MSYS2 的 env 转换
#   判定失败，导致 cl 找不到工程头（实测 C1083: ErrorPython.h）。
export INCLUDE="$W_APP;$(cygpath -w "$APP/Packets");$(cygpath -w "$APP/PythonAPI");$W_PYINC;$W_VCDIR\\include;$W_SDKINC\\ucrt;$W_SDKINC\\um;$W_SDKINC\\shared"
export LIB="$W_VCDIR\\lib\\x64;$(cygpath -w "$SDKLIB")\\ucrt\\x64;$(cygpath -w "$SDKLIB")\\um\\x64;$W_PYLIB"

# ASAN 运行时 + CPython DLL 必须在 PATH 上
export PATH="$VCDIR/bin/Hostx64/x64:$PYROOT:$PATH"

BUILD_OPTS=(-nologo -std:c++17 -EHsc -O1 -utf-8 -Zi -fsanitize=address -D_CRT_SECURE_NO_WARNINGS -DPY_SSIZE_T_CLEAN)

build() {   # build <输出名> <额外宏...> <源文件...>
    local exe="$1"; shift
    local log="$OUT_DIR/build_$exe.log"
    # ⚠ 不能用 /Fo<前缀>：cl 对「多个源文件 + /Fo 前缀」报 D8036。
    #   改为在临时目录里执行，让 .obj/.pdb 落在 cwd（源文件都传绝对路径）。
    ( cd "$OUT_DIR" && "$CL" "${BUILD_OPTS[@]}" "$@" \
        -Fe:"$(cygpath -w "$OUT_DIR/$exe.exe")" ) >"$log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ]; then
        echo "编译失败（$exe）rc=$rc；日志：$log"
        iconv -f GBK -t UTF-8 "$log" 2>/dev/null | tail -25 || tail -25 "$log"
        return 1
    fi
    return 0
}

# ---- 生成「修复前形态」副本 ----
OLD_SRC="$OUT_DIR/pkt_module_old.cpp"
PYBIN=""
for p in "$PYROOT/python.exe" "$(command -v python3)" "$(command -v python)"; do
    [ -x "$p" ] || [ -f "$p" ] && { PYBIN="$p"; break; }
done
[ -n "$PYBIN" ] || { echo "[SKIP] 找不到 python 解释器（用于生成修复前副本）"; exit 0; }

"$PYBIN" - "$(cygpath -w "$APP/Packets/pkt_module.cpp")" "$(cygpath -w "$OLD_SRC")" <<'PYEOF'
import io, sys
src_path, dst_path = sys.argv[1], sys.argv[2]
s = io.open(src_path, encoding="utf-8").read()

# 1) 只还原守卫这一处：64 位域 -> int 域
FIXED = "if (n < 0 || (long long)n + (long long)slen > (long long)dlen) {"
BROKEN = "if (n < 0 || n + (int)slen > dlen) {"
assert s.count(FIXED) == 1, "守卫形态与预期不符（count=%d）：%s" % (s.count(FIXED), FIXED)
s = s.replace(FIXED, BROKEN)

# 2) 模块改名，避免与真身模块在一个进程里重名
assert s.count("PyInit_pkt(") == 1, "PyInit_pkt 出现次数异常"
s = s.replace("PyInit_pkt(", "PyInit_pktold(")

# 3) 给副本加醒目标记，防止被误当成生产源码
s = "// ⚠ 本文件由 tools/pkt_unpack_bounds_test.sh 从 application/Packets/pkt_module.cpp\n" \
    "//   自动生成，只用于「修复前形态」对照实验，**不是**生产源码。\n" + s

io.open(dst_path, "w", encoding="utf-8", newline="\n").write(s)
print("已生成修复前副本:", dst_path)
PYEOF
[ -f "$OLD_SRC" ] || { echo "生成修复前副本失败"; exit 2; }
# 复核替换真的发生了（否则 old 分支测不到东西）
grep -q "n + (int)slen > dlen" "$OLD_SRC" || { echo "副本未包含修复前守卫形态，实验无效"; exit 2; }
grep -q "PyInit_pktold" "$OLD_SRC" || { echo "副本未改名，实验无效"; exit 2; }

echo "=== 编译 new（真身 pkt_module.cpp）==="
build new "" "$(cygpath -w "$DRIVER")" "$(cygpath -w "$APP/Packets/pkt_module.cpp")" || exit 1

echo "=== 编译 old（修复前形态副本）==="
build old "-DUSE_OLD_MODULE" "$(cygpath -w "$DRIVER")" "$(cygpath -w "$OLD_SRC")" || exit 1

echo
echo "=== [1/2] 运行 new：必须全部通过 ==="
"$OUT_DIR/new.exe" > "$OUT_DIR/new.out" 2>&1
rc_new=$?
cat "$OUT_DIR/new.out"
echo "new 退出码=$rc_new"

if [ $rc_new -ne 0 ] || grep -q "\[FAIL\]" "$OUT_DIR/new.out"; then
    echo ">>> 结论：FAIL —— 修复后的形态未通过（见上）"
    find "$OUT_DIR" -maxdepth 1 -type f -delete 2>/dev/null
    exit 1
fi

echo
echo "=== [2/2] 运行 old：必须越界读（崩溃 / ASAN 报告）==="
"$OUT_DIR/old.exe" > "$OUT_DIR/old.out" 2>&1
rc_old=$?
head -25 "$OUT_DIR/old.out"
echo "old 退出码=$rc_old"

ok_old=0
if [ $rc_old -ne 0 ]; then ok_old=1; fi
if grep -q "AddressSanitizer" "$OUT_DIR/old.out"; then ok_old=1; fi

echo
if [ $ok_old -eq 1 ]; then
    echo ">>> 结论：PASS —— 修复前形态在该输入下越界/崩溃（缺陷坐实），修复后干净拒绝。"
    find "$OUT_DIR" -maxdepth 1 -type f -delete 2>/dev/null
    exit 0
fi
echo ">>> 结论：FAIL —— 修复前形态居然没崩，说明本实验的输入没有触发截断路径（实验无效）"
find "$OUT_DIR" -maxdepth 1 -type f -delete 2>/dev/null
exit 1
