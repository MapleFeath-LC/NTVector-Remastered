# -*- coding: utf-8 -*-
r"""一次性维护脚本：把「源文件\未分组」里的 17 个 .cpp 按真实目录归组，
并删除该空筛选器声明。

归组规则（与既有惯例对齐）：
  Core\*.cpp     -> 源文件\Core        （新建，镜像 头文件\Core）
  NBT\*.cpp      -> 源文件\NBT         （新建，镜像 头文件\NBT）
  Python\*.cpp   -> 源文件\Python      （新建，镜像 头文件\Python）
  PythonAPI\*.cpp-> 源文件\PythonAPI   （新建，镜像 头文件\PythonAPI）
  Packets\EntityStateStore.cpp -> 头文件\packet\packets（该目录 42 个 .cpp 的主流组）

每一步都带断言（锚点必须恰好出现一次），失败即退出不动文件。
"""
import io
import sys
import uuid

P = "application/application.vcxproj.filters"

MAP = {
    "Core\\VectorConsole.cpp":          "源文件\\Core",
    "Core\\VectorUI.cpp":               "源文件\\Core",
    "NBT\\NbtIo.cpp":                   "源文件\\NBT",
    "NBT\\Tag.cpp":                     "源文件\\NBT",
    "Packets\\EntityStateStore.cpp":    "头文件\\packet\\packets",
    "Python\\py_json_bridge.cpp":       "源文件\\Python",
    "Python\\py_prism.cpp":             "源文件\\Python",
    "Python\\py_prism_game.cpp":        "源文件\\Python",
    "Python\\py_tooldelta_frame.cpp":   "源文件\\Python",
    "Python\\py_tooldelta_game_utils.cpp": "源文件\\Python",
    "Python\\py_tooldelta_native.cpp":  "源文件\\Python",
    "Python\\py_tooldelta_shared.cpp":  "源文件\\Python",
    "PythonAPI\\ErrorPython.cpp":       "源文件\\PythonAPI",
    "PythonAPI\\GameStatePython.cpp":   "源文件\\PythonAPI",
    "PythonAPI\\NbtPython.cpp":         "源文件\\PythonAPI",
    "PythonAPI\\PacketPython.cpp":      "源文件\\PythonAPI",
    "PythonAPI\\StructuredProtocol.cpp": "源文件\\PythonAPI",
}

def replace_once(text, old, new, what):
    n = text.count(old)
    if n != 1:
        raise SystemExit("锚点不是恰好一次（%d 次）：%s" % (n, what))
    return text.replace(old, new)

def main():
    text = io.open(P, encoding="utf-8-sig", newline="").read()

    # 1) 17 个条目重指
    for path, newf in sorted(MAP.items()):
        old = ('<ClCompile Include="%s">\n      <Filter>源文件\\未分组</Filter>\n    </ClCompile>' % path)
        new = ('<ClCompile Include="%s">\n      <Filter>%s</Filter>\n    </ClCompile>' % (path, newf))
        text = replace_once(text, old, new, "条目 " + path)

    # 2) 新增 4 个分组声明（按字母序插入：Core 在 Manager 前；NBT/Python/PythonAPI 在 PythonRuntimeSysEngine 前）
    def decl(name):
        return ('    <Filter Include="%s">\n      <UniqueIdentifier>{%s}</UniqueIdentifier>\n    </Filter>\n'
                % (name, uuid.uuid4()))

    anchor_mgr = '    <Filter Include="源文件\\Manager">'
    if text.count(anchor_mgr) != 1:
        raise SystemExit("锚点 源文件\\Manager 声明异常")
    text = text.replace(anchor_mgr, decl("源文件\\Core") + anchor_mgr)

    anchor_prs = '    <Filter Include="源文件\\PythonRuntimeSysEngine">'
    if text.count(anchor_prs) != 1:
        raise SystemExit("锚点 源文件\\PythonRuntimeSysEngine 声明异常")
    text = text.replace(anchor_prs,
                        decl("源文件\\NBT") + decl("源文件\\Python") + decl("源文件\\PythonAPI") + anchor_prs)

    # 3) 删除空的「源文件\未分组」声明
    old_decl = ('    <Filter Include="源文件\\未分组">\n'
                '      <UniqueIdentifier>{d5419dc4-d4e9-433c-b01a-6e41cb7faa9f}</UniqueIdentifier>\n'
                '    </Filter>\n')
    text = replace_once(text, old_decl, "", "源文件\\未分组 声明")

    # 4) 终检
    if "未分组" in text:
        raise SystemExit("仍有「未分组」残留")
    for f in ("源文件\\Core", "源文件\\NBT", "源文件\\Python", "源文件\\PythonAPI"):
        n = text.count("<Filter>%s</Filter>" % f)
        expect = sum(1 for v in MAP.values() if v == f)
        if n != expect:
            raise SystemExit("分组 %s 使用数 %d != 预期 %d" % (f, n, expect))
        if text.count('<Filter Include="%s">' % f) != 1:
            raise SystemExit("分组 %s 声明缺失或重复" % f)

    io.open(P, "w", encoding="utf-8-sig", newline="").write(text)
    print("OK：17 条重指 + 4 个新分组声明 + 删除「源文件\\未分组」")

if __name__ == "__main__":
    main()
