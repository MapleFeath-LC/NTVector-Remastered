#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从 C 侧注册点抽取 B 类「实现未声明」函数，生成可粘贴进 .pyi 的 def 行。

用法：
    python tools/_gen_pyi_gaps.py              # 打印所有模块的缺失声明
    python tools/_gen_pyi_gaps.py neolib       # 只打印 neolib

抽取链路（与 _audit_pyapi.py 同口径）：
  1. `PyMODINIT_FUNC PyInit_<mod>()` 定位模块（含 PyModule_AddFunctions(m, get_X_methods())）
  2. 聚合 getter -> 收集全部 PyMethodDef 表
  3. 表项 {"name", (PyCFunction)fn, flags, "signature"}：name 为注册名，signature 为可读签名
  4. 补签：函数上方 `// name(args) -> ret` 注释
pybind 模块：`.def("n") / .def_static("n") / .def(py::init<>())`。
"""
import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# 模块 -> 现有 stub 路径
STUB = {
    "neolib":   "application/PythonAPI/Stubs/neolib.pyi",
    "tooldelta": "application/PythonAPI/Stubs/tooldelta.pyi",
    "engine":   "application/PythonAPI/Stubs/engine.pyi",
    "tools":    "application/PythonAPI/Stubs/tools.pyi",
    "nbt":      "application/PythonAPI/Stubs/nbt.pyi",
    "packets":  "application/PythonAPI/Stubs/packets.pyi",
    "tan_lobby_game_clicpp_wrapper": "application/PythonAPI/Stubs/tan_lobby_game_clicpp_wrapper.pyi",
}

ALL_SRC = []
for dp, _dn, fn in os.walk(os.path.join(ROOT, "application")):
    for f in fn:
        if f.endswith((".cpp", ".h", ".cc")):
            ALL_SRC.append(os.path.join(dp, f))

RE_ENTRY = re.compile(r'\{\s*"([^"]+)"\s*,\s*\(PyCFunction\)[^,]+,\s*[^,]+,\s*"([^"]*)"')
RE_TABLE = re.compile(r"PyMethodDef\s+(\w+)\s*\[\s*\]\s*=\s*\{")
RE_MODDEF = re.compile(r"\{(?:\s*\w+\s*,\s*)\"?(\w+)\"?\s*,\s*(\w+)\s*,\s*\"([^\"]*)\"")  # 模板矩阵（未用）
RE_PYBIND_MOD = re.compile(r"PYBIND11_MODULE\s*\(\s*(\w+)\s*,\s*(\w+)\s*\)")
RE_INIT = re.compile(r"PyMODINIT_FUNC\s+PyInit_(\w+)\s*\(")
RE_ADDFN = re.compile(r"PyModule_AddFunctions\s*\(\s*\w+\s*,\s*(\w+)\s*\(\s*\)\s*\)")
RE_GETTER = re.compile(r"PyMethodDef\s*\*\s*(\w+)\s*\(\s*void\s*\)\s*\{")
RE_CMT = re.compile(r"^//\s*([a-zA-Z_]\w*)\s*\(([^)]*)\)\s*(?:->\s*([^\n（(]+))?")


def load(path):
    return io.open(path, encoding="utf-8", errors="replace").read()


def _brace_body(src, brace):
    """返回 src 中 `{` 位置 brace 起、花括号配平的那段体内文本（不含两侧花括号）。

    这一小段在文件里原本被内联复制了三处（方法表 / PyInit 体 / PyModuleDef 体），
    加第三处时抽成函数 —— 三份手写配平循环里任何一处写错都会静默退化成空串。
    """
    depth, i = 0, brace
    while i < len(src):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[brace + 1:i]
        i += 1
    return ""


def strip_block_comments(s):
    return re.sub(r"/\*.*?\*/", "", s, flags=re.S)


def build_index():
    """返回 (tables, getters, mods)
    tables: {table_name: {fn_name: sig}}
    getters: {getter_name: table_name}
    mods: {mod_name: set(table_names)}
    """
    tables, getters, mods = {}, {}, {}
    moddef_bodies, pending_moddefs = {}, {}
    for p in ALL_SRC:
        src = strip_block_comments(load(p))
        # PyModuleDef 结构体（`static struct PyModuleDef neolibmodule = { ..., NeoLibMethods };`）
        # 体里记录「出现过的方法表名」，供 pass 2 解析 PyModule_Create 路径。
        for m in re.finditer(r"PyModuleDef\s+(\w+)\s*=\s*\{", src):
            body = _brace_body(src, src.find("{", m.end() - 1))
            moddef_bodies.setdefault(m.group(1), set()).update(
                re.findall(r"[A-Za-z_]\w+", body))
        for m in RE_TABLE.finditer(src):
            body = _brace_body(src, src.find("{", m.end() - 1))
            ent = {}
            for e in RE_ENTRY.finditer(body):
                ent[e.group(1)] = e.group(2).strip()
            tables.setdefault(m.group(1), {}).update(ent)
        for m in RE_GETTER.finditer(src):
            # 找该 getter 函数体内的 return X;
            seg = src[m.end():m.end() + 400]
            r = re.search(r"return\s+(\w+)\s*;", seg)
            if r:
                getters[m.group(1)] = r.group(1)
        for m in RE_INIT.finditer(src):
            modname = m.group(1)
            body = _brace_body(src, src.find("{", m.end() - 1))
            ts = mods.setdefault(modname, set())
            for d in re.finditer(r"PyModule_AddFunctions\s*\(\s*\w+\s*,\s*(\w+)\s*\(\s*\)\s*\)", body):
                g = d.group(1)
                if g in getters:
                    ts.add(getters[g])
            # ⚠ 还必须认 `PyModule_Create(&moddef)`：此时方法表在 PyModuleDef 的
            #   m_methods 字段里，**没有** PyModule_AddFunctions 调用。
            #   只认 AddFunctions 时，neolib / engine / nbt … 这些模块会被静默算成
            #   「0 个方法」⇒ 全部模块一律打印「缺失 0 个」（假绿）。留在待解析表里，
            #   等 pass 2（tables 已建好）再展开。
            for d in re.finditer(r"PyModule_Create2?\s*\(\s*&\s*(\w+)\s*[,)]", body):
                pending_moddefs.setdefault(modname, set()).add(d.group(1))

    # pass 2：把 PyModuleDef 结构体里出现的方法表名解析出来。
    #   PyModuleDef 的字段顺序固定为 HEAD_INIT, name, doc, size, methods, ...，
    #   但直接按「体里出现的方法表标识符」匹配更稳（不依赖字段位置与注释）。
    for modname, defnames in pending_moddefs.items():
        ts = mods.setdefault(modname, set())
        for dn in defnames:
            for tbl in moddef_bodies.get(dn, ()):
                if tbl in tables:
                    ts.add(tbl)
    return tables, getters, mods


def collect_comment_sigs():
    sigs = {}
    for p in ALL_SRC:
        for line in load(p).splitlines():
            m = RE_CMT.match(line.strip())
            if m:
                sigs.setdefault(m.group(1), (m.group(2).strip(), (m.group(3) or "").strip()))
    return sigs


def _fmt_arg(a):
    """把签名词转成一个带注解的 .pyi 形参。

    ⚠ 必须处理「带默认值」的形参：`timeout_ms=0` 直接拼 `": Any"` 会得到
    `timeout_ms=0: Any` —— **不是合法 Python**，粘进 .pyi 就是一个语法错误。
    （第 73 轮给 neolib 加 request_structure 时踩到。）
    """
    a = a.strip().lstrip("*")
    if not a:
        return None
    if "=" in a:
        nm, dv = a.split("=", 1)
        nm = nm.strip()
        dv = dv.strip()
        if not nm:
            nm = "arg"
        return "%s: Any = %s" % (nm, dv) if dv else "%s: Any" % nm
    toks = a.split()
    return "%s: Any" % (toks[0] if toks else "arg")


def gen(mod, tables, mods, cmts):
    stub_path = STUB.get(mod)
    if not stub_path or not os.path.exists(os.path.join(ROOT, stub_path)):
        return None, "无 stub"
    stub = load(os.path.join(ROOT, stub_path))
    declared = set(re.findall(r"^\s*(?:async\s+)?def\s+([a-zA-Z_]\w*)", stub, re.M))
    declared |= set(re.findall(r"^\s*class\s+([a-zA-Z_]\w*)", stub, re.M))

    impl = {}
    for t in mods.get(mod, ()):       # C-API：聚合各表
        impl.update(tables.get(t, {}))

    # pybind 模块兜底：模块名 = PYBIND11_MODULE 的第一个参数
    if not impl:
        for p in ALL_SRC:
            src = strip_block_comments(load(p))
            m = re.search(r"PYBIND11_MODULE\s*\(\s*%s\s*,\s*(\w+)\s*\)" % re.escape(mod), src)
            if m:
                var = m.group(1)
                nxt = src.find("PYBIND11_MODULE", m.end())
                block = src[m.end():nxt if nxt > 0 else len(src)]
                for e in re.finditer(r"\.def(?:_static)?\s*\(\s*\"([^\"]+)\"", block):
                    impl[e.group(1)] = ""
                break

    missing = sorted(x for x in impl if x not in declared and not x.startswith("_"))
    lines = []
    for n in missing:
        c = cmts.get(n)
        if c:
            args, ret = c
            parts = [_fmt_arg(a) for a in args.split(",")] if args else []
            arglist = ", ".join(p for p in parts if p)
            lines.append("def %s(%s) -> Any: ...  # %s" % (n, arglist, ret or ""))
        else:
            lines.append("def %s(*args: Any, **kwargs: Any) -> Any: ..." % n)
    return (missing, lines), None


def main():
    tables, getters, mods = build_index()
    cmts = collect_comment_sigs()
    targets = sys.argv[1:] or sorted(STUB)
    for mod in targets:
        res, err = gen(mod, tables, mods, cmts)
        if err:
            print("## [%s] %s" % (mod, err)); continue
        missing, lines = res
        print("## [%s] 缺失 %d 个" % (mod, len(missing)))
        for l in lines:
            print(l)
        print()


if __name__ == "__main__":
    main()
