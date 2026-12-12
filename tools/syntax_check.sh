#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# 语法自检 harness（只查语法，不产出 obj）—— 为「本机 MSVC 被安全策略拦住、
# 无法走 build.bat」而准备：手工拼 INCLUDE，用 cl /Zs 逐文件过一遍。
#
# ⚠ 为什么不用 vcvars64.bat：它内部调 reg.exe 读注册表，被本机安全策略拦截，
#   结果是 INCLUDE/LIB 一条都没设上，cl 会报一堆假 C1083。这里改成显式拼路径。
# ⚠ 结果一律落盘再读：终端输出遇非 ASCII（源码里的中文诊断）会乱码。
#
# 用法：
#   bash tools/syntax_check.sh                 # 检查默认文件集
#   bash tools/syntax_check.sh <源文件> [...]  # 检查指定源文件
#   bash tools/syntax_check.sh --selftest      # 阳性对照：确认检查器真的能报错
# 退出码：0 = 全部通过；1 = 有文件报错（明细见 tools/_syntax_report.txt）
# ---------------------------------------------------------------------------
set -u

ROOT="E:/source_code/Vector_312/Vector"
APP="$ROOT/application"
OUT="$ROOT/tools/_syntax_report.txt"
MSVC="C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207"
SDK="C:/Program Files (x86)/Windows Kits/10"
SDKVER="10.0.26100.0"
PYINC="C:/Users/Admin/AppData/Local/Programs/Python/Python312/include"

CL="$MSVC/bin/Hostx64/x64/cl.exe"
if [ ! -x "$CL" ]; then
  echo "cl.exe 不存在：$CL" > "$OUT"
  exit 1
fi

export INCLUDE="$APP;$APP/include/include;$APP/include/SLikeNet-master/Source;$APP/include/openssl_3.5.1;$APP/include/zlib-1.3.1;$APP/include/websockets;$APP/include/pybind11;$APP/include/libdatachannel;$PYINC;$PYINC/../PC;$MSVC/include;$SDK/Include/$SDKVER/ucrt;$SDK/Include/$SDKVER/shared;$SDK/Include/$SDKVER/um;$SDK/Include/$SDKVER/winrt;$SDK/Include/$SDKVER/cppwinrt"

DEFS=(
  /DWIN32 /DNDEBUG /D_CONSOLE /DOPENSSL_STATIC /D_RAKNET_LIB
  /DPY_SSIZE_T_CLEAN /DPy_ENABLE_SHARED
  /D_CRT_SECURE_NO_WARNINGS /D_WINSOCK_DEPRECATED_NO_WARNINGS
)
# ⚠ /utf-8 是必需的：源码里有大量中文注释，缺了它 MSVC 会按当前代码页(936)解码 UTF-8 字节，
#   解出来的“字符”可能吞掉换行/制造怪 token，于是报一堆与源码无关的假 C2059。
OPTS=(/nologo /Zs /std:c++20 /EHsc /utf-8 /W0 /wd4996 /wd4267 /wd4244 /wd4018)

# ⚠ Git Bash(MSYS2) 会把手以 `/` 开头的参数当成路径做转换：`/nologo` 会被改写成
#   `C:/.../PortableGit/.../nologo`，于是选项全部失效（`/utf-8` 也没生效，
#   源码里的中文注释会按 GBK 解码，报出一堆假 C2059）。必须在调 cl 之前关掉转换。
export MSYS2_ARG_CONV_EXCL='*'
export MSYS_NO_PATHCONV=1

if [ "$#" -gt 0 ] && [ "$1" = "--selftest" ]; then
  # 阳性对照：必须证明检查器「真的看了东西、也真的能报错」。
  # 自检文件写进系统临时目录，不落在工程里（tools/ 只该放正式工具）。
  # ⚠ 必须 TMPDIR=/tmp 强制 POSIX 形式路径：本机 TMP/TEMP 是 Windows 形式
  #   (C:\Users\...\Temp\xxx)，而本环境的 safe-delete 钩子会以
  #   [SAFE_DELETE_INVALID_PATH] embedded drive prefix is not allowed 拒绝
  #   任何带盘符前缀的删除 —— 于是清理那一步失败、自检永远报不出结果。
  TMPD="$(TMPDIR=/tmp mktemp -d)"
  # MSYS_NO_PATHCONV 已开，cl 拿到 /tmp/... 会找不到文件 ⇒ 显式转成 Windows 路径。
  TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
  printf 'int main(){ return 0; }\n' > "$TMPD/good.cpp"
  printf 'int main(){ int x = ; return 0; }\n' > "$TMPD/bad.cpp"
  echo "--- 阳性对照（期望 good=OK / bad=FAIL）---" > "$OUT"
  for f in "$TMPW\\good.cpp" "$TMPW\\bad.cpp"; do
    echo "=== CHECK: $f" >> "$OUT"
    "$CL" "${OPTS[@]}" "${DEFS[@]}" "$f" >> "$OUT" 2>&1
    if [ $? -ne 0 ]; then echo "=== FAIL: $f" >> "$OUT"; else echo "=== OK: $f" >> "$OUT"; fi
  done
  # 逐个删文件 + rmdir，不用 `rm -rf`：递归删除在任何带盘符的路径上都会被钩子拦下。
  rm -f "$TMPD/good.cpp" "$TMPD/bad.cpp" 2>/dev/null
  rmdir "$TMPD" 2>/dev/null
  if grep -q "=== FAIL: .*bad.cpp" "$OUT" && grep -q "=== OK: .*good.cpp" "$OUT"; then
    echo "--- 自检通过：good 过 / bad 挂" >> "$OUT"
    exit 0
  fi
  echo "--- 自检失败：检查器不可信，先修它再信它的结论" >> "$OUT"
  exit 1
fi

if [ "$#" -gt 0 ]; then
  FILES=("$@")
else
  FILES=(
    "$APP/Network/ConnectInstance.cpp"
    "$APP/Core/CallbackManager.cpp"
    "$APP/Core/ClientInstance.cpp"
    "$APP/Packets/ServerboundLoadingScreen.cpp"
    "$APP/Packets/ChunkRadiusUpdated.cpp"
    "$APP/Packets/SetBlockPackets.cpp"
    "$APP/Packets/TickSync.cpp"
  )
fi

: > "$OUT"
FAILED=0
for f in "${FILES[@]}"; do
  if [ ! -f "$f" ]; then
    echo "=== MISSING: $f" >> "$OUT"
    FAILED=1
    continue
  fi
  echo "=== CHECK: $f" >> "$OUT"

  # ⚠⚠ 头文件不能直接喂给 cl /Zs：cl 会报
  #     D9024「无法识别的源文件类型」+ D9027「源文件被忽略」+ D9021「没有执行操作」，
  #   然后**退出码仍为 0** ⇒ 头文件被静默判 OK 而实际一行都没编译。
  #   （踩过：改完 ZlibCompress.h / ZlibHelper.h 得到 3 个 OK，全是假的。）
  #   修法：为头文件现场生成一个只 #include 它的临时 TU，编译 TU。
  case "$f" in
    *.h|*.hpp)
      TMPD="$(TMPDIR=/tmp mktemp -d)"
      SHIM="$TMPD/_hdr_probe.cpp"
      # 用基名 include：INCLUDE 里已含 application/ 与 application/include/，
      # 故若 .h 不在包含路径上，这里会如实报 C1083（也是我们想要的判据）。
      # ⚠ 参数既可能是相对路径（application/Crypto/X.h）也可能是绝对路径
      #   （$APP/Crypto/X.h），统一剥掉「application/」这一段再 include，
      #   否则 C1083 假失败（踩过：rel 未剥离 ⇒ 三个头全部 C1083）。
      case "$f" in
        "$APP"/*) rel="${f#"$APP"/}" ;;
        application/*) rel="${f#application/}" ;;
        *) rel="$f" ;;
      esac
      printf '#include "%s"\n' "$rel" > "$SHIM"
      TMPW="$(cygpath -w "$TMPD" 2>/dev/null || echo "$TMPD")"
      "$CL" "${OPTS[@]}" "${DEFS[@]}" "$TMPW\\_hdr_probe.cpp" >> "$OUT" 2>&1
      rc=$?
      # 双重判据：退出码之外再看有没有 D902x「文件被忽略」—— 这是静默骗过退出码的唯一信号。
      if grep -qE "D9024|D9027|D9021" "$OUT"; then
        echo "=== FAIL(header-ignored): $f（cl 忽略了该文件，需确认包含路径）" >> "$OUT"
        FAILED=1
      elif [ $rc -ne 0 ]; then
        echo "=== FAIL(rc=$rc): $f" >> "$OUT"
        FAILED=1
      else
        echo "=== OK: $f" >> "$OUT"
      fi
      rm -f "$SHIM" 2>/dev/null; rmdir "$TMPD" 2>/dev/null
      ;;
    *)
      "$CL" "${OPTS[@]}" "${DEFS[@]}" "$f" >> "$OUT" 2>&1
      rc=$?
      if [ $rc -ne 0 ]; then
        echo "=== FAIL(rc=$rc): $f" >> "$OUT"
        FAILED=1
      else
        echo "=== OK: $f" >> "$OUT"
      fi
      ;;
  esac
done

echo "--- 结束：FAILED=$FAILED（明细见 $OUT）" >> "$OUT"
exit $FAILED
