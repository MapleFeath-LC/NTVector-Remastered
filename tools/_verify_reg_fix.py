# -*- coding: utf-8 -*-
"""一次性阳性对照：验证 _reg_vcxproj.py 修复后的追加分支不再产生嵌套。"""
import sys
import os
import re
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__))))
from _reg_vcxproj import insert_sorted, three_line
from _audit_vcxproj_reg import check_structure

# ① 追加分支：新条目名字比组内全部大（旧版在此把块插进宿主元素内部 = 嵌套）
lines = [
    '<?xml version="1.0" encoding="utf-8"?>',
    '<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">',
    '  <ItemGroup>',
    '    <ClCompile Include="Packets\\Aaa.cpp">',
    '      <Filter>头文件\\packet</Filter>',
    '    </ClCompile>',
    '    <ClCompile Include="Packets\\Zzz.cpp">',
    '      <Filter>头文件\\packet</Filter>',
    '    </ClCompile>',
    '  </ItemGroup>',
    '</Project>',
]
rx = re.compile(r'<ClCompile Include="(Packets\\[^"]+\.cpp)">')
assert insert_sorted(lines, rx, "Packets\\ZzzLast.cpp",
                     three_line("ClCompile", "Packets\\ZzzLast.cpp", "头文件\\packet")) is True

tmp = tempfile.mktemp(suffix=".filters")
with open(tmp, "w", encoding="utf-8") as f:
    f.write("\n".join(lines))
problems = check_structure(tmp, "追加分支产物")
os.remove(tmp)
assert not problems, problems

# 位置断言：新块必须在最后一个宿主的闭合行（开标签+2）之后
i_zzz = lines.index('    <ClCompile Include="Packets\\Zzz.cpp">')
i_new = lines.index('    <ClCompile Include="Packets\\ZzzLast.cpp">')
assert i_new >= i_zzz + 3, "新块未在宿主闭合之后: zzz=%d new=%d" % (i_zzz, i_new)
print("① 追加分支（真实插入）: 平铺正确、结构健康 OK")

# ② 已存在则跳过（幂等）
assert insert_sorted(lines, rx, "Packets\\Aaa.cpp",
                     three_line("ClCompile", "Packets\\Aaa.cpp", "X")) is False
print("② 幂等跳过 OK")

# ③ 中间序插入也安全（插在锚点开标签行之前 = 块外）
lines2 = [
    '<?xml version="1.0" encoding="utf-8"?>',
    '<Project>',
    '  <ItemGroup>',
    '    <ClCompile Include="Packets\\Mmm.cpp">',
    '      <Filter>F</Filter>',
    '    </ClCompile>',
    '  </ItemGroup>',
    '</Project>',
]
assert insert_sorted(lines2, rx, "Packets\\Bbb.cpp",
                     three_line("ClCompile", "Packets\\Bbb.cpp", "F")) is True
tmp = tempfile.mktemp(suffix=".filters")
with open(tmp, "w", encoding="utf-8") as f:
    f.write("\n".join(lines2))
problems = check_structure(tmp, "中间序插入产物")
os.remove(tmp)
assert not problems, problems
print("③ 中间序插入: 结构健康 OK")
print("=== 全部对照 PASS")
