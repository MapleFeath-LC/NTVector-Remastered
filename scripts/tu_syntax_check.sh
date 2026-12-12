#!/bin/bash
# 逐 TU 语法/语义检查：cl /Zs 只做前端分析，不产出 obj，不需要可写的构建目录。
# 包含路径严格按 application.vcxproj 的 IncludePath（含 Python312 与 D:\libarys 映射到工程内副本）。
CL='/c/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231/bin/Hostx64/x64/cl.exe'
cd 'E:/source_code/Vector_312/Vector' || exit 1
cat > cl_inc.rsp <<'EOF'
-nologo
-Zs
-std:c++17
-EHsc
-utf-8
-D_CRT_SECURE_NO_WARNINGS
-I"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231\include"
-I"C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\ucrt"
-I"C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\um"
-I"C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\shared"
-I"C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\winrt"
-I"C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\cppwinrt"
EOF
export MSYS2_ARG_CONV_EXCL='*'
INC="-Iapplication -Iapplication/include/include -Iapplication/include/SLikeNet-master/Source -Iapplication/include/openssl_3.5.1 -IC:/Users/Admin/AppData/Local/Programs/Python/Python312/include -Iapplication/include/zlib-1.3.1 -Iapplication/include/websockets -Iapplication/include/pybind11 -Iapplication/include/libdatachannel -Ithird_party/jsoncpp/include -Ithird_party/libwebsockets/include"
OUT=/tmp/tu3.txt
: > $OUT
n=0; ok=0; bad=0
for f in $(find application -name '*.cpp' -not -path 'application/include/*' | sort); do
  n=$((n+1))
  res=$("$CL" @cl_inc.rsp $INC "$f" 2>&1 | grep -E ' error (C|L)' | head -2)
  if [ -z "$res" ]; then ok=$((ok+1)); else bad=$((bad+1)); echo "FAIL $f :: $res" >> $OUT; fi
done
echo "TOTAL=$n OK=$ok FAIL=$bad" >> $OUT
