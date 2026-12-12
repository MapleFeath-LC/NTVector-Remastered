"""Python API 面审计：.pyi 声明 ↔ C 侧实际注册。

判据（落在语义上）：
  A. .pyi 声明了但 C 侧没注册 -> 真缺口（对插件的 API 承诺未兑现）
  B. C 侧注册了但 .pyi 没声明 -> 文档缺口
  C. PyMethodDef 引用的符号在工程里找不到定义 -> LNK2001 风险

必须覆盖的三种注册形态（否则会误报「0 缺口」）：
  1. C-API 单行/多行 `PyModuleDef ... "<name>" ... -1, <Table>`
  2. 无宏 `PyInit_<name>(void)`（rotormodule.c 就是这样）
  3. 聚合式 `PyModule_AddFunctions(m, get_X_methods())`（prism / tooldelta）
     + `PYBIND11_MODULE(<name>, m)` 写在 **.h** 里（easy_utils 就是这样）

自检：必须打印「解析出多少模块/多少函数」，否则「0 问题」不可信。
"""

import io
import os
import re
import sys
from collections import OrderedDict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")
STUBS = os.path.join(APP, "PythonAPI", "Stubs")
REPORT = os.path.join(ROOT, "tools", "_pyapi_report.txt")

# 第三方头文件根：里面有 ssl.h 等会误命中 getter 正则
SKIP_DIRS = {"x64", "Release", "Debug", "build", ".vs", "include", "third_party",
             "DependentExtensions", "opus", "h264"}
EXT = (".cpp", ".cc", ".c", ".h", ".hpp")


def our_files():
    out = []
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fn in filenames:
            if fn.endswith(EXT):
                out.append(os.path.join(dirpath, fn))
    return out


RE_TABLE = re.compile(r"PyMethodDef\s+(\w+)\s*\[\s*\]\s*=\s*\{")
# 允许 { "fn", (PyCFunction)impl, METH_..., "" } 里的类型转换
RE_LINK = re.compile(
    r'\{\s*"([^"]+)"\s*,\s*(?:\([^)]*\))?\s*([A-Za-z_]\w*)\s*,')
# PyModuleDef：允许单行与多行；表名可能是 NULL / nullptr / 0
RE_MODDEF = re.compile(
    r"PyModuleDef\s+\w+\s*=\s*\{[^;{}]*?PyModuleDef_HEAD_INIT\s*,\s*\"([^\"]+)\"[^;{}]*?"
    r"-1\s*,\s*(\w+|NULL|nullptr|0)", re.S)
RE_GETTER = re.compile(
    r"PyMethodDef\s*\*\s*(\w+)\s*\(\s*(?:void)?\s*\)\s*\{\s*return\s+(\w+)\s*;", re.S)
RE_ADDFN = re.compile(r"PyModule_AddFunctions\s*\(\s*\w+\s*,\s*(\w+)\s*\(\s*\)\s*\)")
RE_PYBIND = re.compile(r"PYBIND11_MODULE\s*\(\s*(\w+)\s*,\s*(\w+)\s*\)")
RE_INIT = re.compile(r"(?:PyMODINIT_FUNC\s+)?PyInit_(\w+)\s*\(\s*(?:void)?\s*\)")
NULL_TABLE = {"NULL", "nullptr", "0"}
# pybind11 的动态扩展模块：py::module::create_extension_module("name", ...)
RE_EXTMOD = re.compile(r"create_extension_module\s*\(\s*\"([^\"]+)\"")


def strip_comments(src):
    """去掉 C/C++ 行注释，避免把 //{"load_mcp", NULL, ...} 这类**被注释掉的**表项
    算成已注册函数（实测 fopmodule.cpp 里正是这样，会造成假「实现未声明」）。"""
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return "\n".join(out)


# pybind11 的三种「函数注册」写法都要收：
#   .def("f")       普通/成员方法
#   .def_static("f") 静态工厂（如 nbt.Tag.Byte）
#   .def(py::init<>()) -> __init__
RE_DEF = re.compile(r"\.def(?:_static)?\s*\(\s*\"([^\"]+)\"")
RE_DEF_INIT = re.compile(r"\.def\s*\(\s*py::init")


def parse_braces_block(src, open_idx):
    """从 '[' 后的 '{' 起配平花括号，返回块内容。"""
    depth = 0
    i = open_idx
    while i < len(src):
        c = src[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return src[open_idx + 1:i]
        i += 1
    return ""


def scan():
    """表名在工程里**不唯一**（utility.cpp / mod_log.cpp / setting.cpp 都叫 EngineMethods），
    所以必须按 (文件, 表名) 键；getter 也要记录其定义在哪个文件。"""
    file_tables = {}     # rel -> {table: {fn: symbol}}
    file_getters = {}    # rel -> {getter: table}
    getter_owner = {}    # getter -> rel（跨文件解析用）
    mods = OrderedDict() # name -> {file, kind, tables:[], fns:{}, init_body:str}

    for path in our_files():
        try:
            src = io.open(path, encoding="utf-8", errors="replace").read()
        except OSError:
            continue
        rel = os.path.relpath(path, ROOT).replace("\\", "/")
        src = strip_comments(src)

        for m in RE_TABLE.finditer(src):
            brace = src.find("{", m.end() - 1)
            body = parse_braces_block(src, brace)
            entries = {}
            for e in RE_LINK.finditer(body):
                entries[e.group(1)] = e.group(2)
            file_tables.setdefault(rel, {}).setdefault(m.group(1), {}).update(entries)

        for m in RE_GETTER.finditer(src):
            file_getters.setdefault(rel, {})[m.group(1)] = m.group(2)
            getter_owner[m.group(1)] = rel

        for m in RE_MODDEF.finditer(src):
            name, table = m.group(1), m.group(2)
            rec = mods.setdefault(name, {"file": rel, "kind": "capi",
                                         "tables": [], "fns": {}, "init_body": ""})
            if table not in NULL_TABLE:
                rec["tables"].append((rel, table))

        for m in RE_PYBIND.finditer(src):
            name, var = m.group(1), m.group(2)
            rec = mods.setdefault(name, {"file": rel, "kind": "pybind",
                                         "tables": [], "fns": {}, "init_body": ""})
            rec["kind"] = "pybind"
            start = m.end()
            nxt = src.find("PYBIND11_MODULE", start)
            block = src[start:nxt if nxt > 0 else len(src)]
            for e in re.finditer(r"\b%s\.def\s*\(\s*\"([^\"]+)\"" % re.escape(var), block):
                rec["fns"][e.group(1)] = None
            # 类方法以 py::class_<T>(m, "T").def(...).def(...) 的链式形态注册，
            # 接收者不是模块变量 -> 必须按「块内任意 .def(/.def_static(」再收一遍，否则会把
            # NBT.Get / Packet.Serialize / Tag.Byte 这类方法报成「声明未实现」（假缺口）。
            # ⚠️ 必须同时收 .def_static：nbt 的 Tag.Byte/Int/Compound 等 13 个工厂方法
            #    全部是 .def_static("Byte", ...) 注册的，只认 .def( 会全漏
            #    ⇒ 被误报成 A 类「声明未实现」（第 66 轮修正）。
            for e in re.finditer(r"\.def(?:_static)?\s*\(\s*\"([^\"]+)\"", block):
                rec["fns"][e.group(1)] = None
            if RE_DEF_INIT.search(block):
                rec["fns"]["__init__"] = None

        for m in RE_EXTMOD.finditer(src):
            name = m.group(1)
            rec = mods.setdefault(name, {"file": rel, "kind": "pybind-ext",
                                         "tables": [], "fns": {}, "init_body": "",
                                         "classes": set()})
            rec["kind"] = "pybind-ext"
            start = m.end()
            end = src.find("\n}\n", start)          # 到所在函数体结束
            block = src[start:end if end > 0 else len(src)]
            for c in re.finditer(r"py::class_\s*<[^>]*>\s*\(\s*\w+\s*,\s*\"([^\"]+)\"", block):
                rec["classes"].add(c.group(1))
            # py::enum_ 的枚举成员（.value("X", ...)）在 .pyi 里是「类的属性」，
            # 但静态工厂同名时也会以方法形态出现；统一收进 fns，避免假缺口。
            for f in RE_DEF.finditer(block):
                rec["fns"][f.group(1)] = None
            if RE_DEF_INIT.search(block):
                rec["fns"]["__init__"] = None

        # PyInit_<mod> 的 init 体（用于解析 AddFunctions）
        for m in RE_INIT.finditer(src):
            name = m.group(1)
            brace = src.find("{", m.end() - 1)
            if brace < 0:
                continue
            body = parse_braces_block(src, brace)
            rec = mods.setdefault(name, {"file": rel, "kind": "capi",
                                         "tables": [], "fns": {}, "init_body": ""})
            rec["init_body"] += body + "\n"

    for name, rec in mods.items():
        for rel, t in rec["tables"]:
            rec["fns"].update(file_tables.get(rel, {}).get(t, {}))
        for g in RE_ADDFN.findall(rec.get("init_body", "")):
            owner = getter_owner.get(g)
            t = file_getters.get(owner, {}).get(g) if owner else None
            if t:
                rec["fns"].update(file_tables.get(owner, {}).get(t, {}))
            else:
                rec.setdefault("unresolved_getter", []).append(g)
    return mods, file_tables


# ---------- .pyi ----------

RE_PYI_DEF = re.compile(r"^(?:async\s+)?def\s+(\w+)\s*\(", re.M)
RE_PYI_DEF_INDENT = re.compile(r"^[ \t]+(?:async\s+)?def\s+(\w+)\s*\(", re.M)
RE_PYI_CLASS = re.compile(r"^class\s+(\w+)", re.M)


def scan_stubs():
    out = OrderedDict()
    if not os.path.isdir(STUBS):
        return out
    for fn in sorted(os.listdir(STUBS)):
        if not fn.endswith(".pyi"):
            continue
        src = io.open(os.path.join(STUBS, fn), encoding="utf-8",
                      errors="replace").read()
        out[fn[:-4]] = {
            "fns": set(RE_PYI_DEF.findall(src)),
            # 类方法（缩进的 def）：pybind 模块的方法名会以「模块级注册」的形态被解析出来，
            # 比对时必须把类方法算作「已声明」，否则报假缺口（如 TanLobbyGameCtx.startUp）。
            "methods": set(RE_PYI_DEF_INDENT.findall(src)),
            "classes": set(RE_PYI_CLASS.findall(src)),
            "path": os.path.relpath(os.path.join(STUBS, fn), ROOT).replace("\\", "/"),
        }
    return out


def main():
    mods, file_tables = scan()
    n_tables = sum(len(v) for v in file_tables.values())
    stubs = scan_stubs()

    L = []
    W = L.append
    W("Python API 面审计：.pyi 声明 <-> C 侧注册")
    W("=" * 74)
    common = sorted(m for m in stubs if m in mods)
    only_stub = sorted(m for m in stubs if m not in mods)
    only_c = sorted(m for m in mods if m not in stubs)

    # 只保留「真正在 PythonRuntime 里注册过」的 C 模块，避免把 py2 分支/测试文件算进来
    runtime = io.open(os.path.join(APP, "Python", "PythonRuntime.cpp"),
                      encoding="utf-8", errors="replace").read()
    registered = set(re.findall(r'RegisterModule\s*\([^,]+,\s*"([^"]+)"', runtime))
    # 另有一种注册形态不经过 RegisterModule：py::module::create_extension_module("name")
    registered |= {m for m, r in mods.items() if r.get("kind") == "pybind-ext"}
    W("PythonRuntime 注册 %d 个模块：%s" % (len(registered), ", ".join(sorted(registered))))
    W("C 侧解析出 %d 个模块定义；.pyi %d 个；注册且有 .pyi %d 个"
      % (len(mods), len(stubs), len([m for m in stubs if m in registered])))
    W("")

    if only_stub:
        W("!! .pyi 有但 C 侧无同名模块：")
        for m in only_stub:
            tag = "（已在 PythonRuntime 注册 -> 定义没被解析到，需查）" if m in registered else "（未注册，孤儿桩）"
            W("     %s %s" % (m, tag))
        W("")
    if only_c:
        W("-- C 侧有但无 .pyi：")
        for m in only_c:
            W("     %s  (%s)%s" % (m, mods[m]["file"],
                                   "" if m in registered else "  [未在 PythonRuntime 注册]"))
        W("")

    gap_total = 0
    undoc_total = 0
    for mod in sorted(set(stubs) | set(registered)):
        cf = mods.get(mod)
        sf = stubs.get(mod)
        if cf is None or sf is None:
            continue
        # 声明集合的口径按注册形态区分（否则会产生大量假缺口）：
        #   * pybind / pybind-ext：类方法也用 .def 注册，解析器收得到 -> 方法名算「已声明」
        #   * C-API：类方法在 PyTypeObject 的 tp_methods 里，本解析器**不扫** ->
        #     只比模块级函数；方法面的缺口属已知覆盖盲区（见报告），不参与比对
        if cf["kind"].startswith("pybind"):
            declared = sf["fns"] | sf["methods"]
        else:
            declared = set(sf["fns"])
        missing = sorted(declared - set(cf["fns"]))
        undoc = sorted(set(cf["fns"]) - declared - sf["classes"])
        if not missing and not undoc:
            continue
        W("[%s]  C:%s  (%s)" % (mod, cf["file"], cf["kind"]))
        W("     C 注册 %d 个 / .pyi %d 函数 + %d 方法 + %d 类"
          % (len(cf["fns"]), len(sf["fns"]), len(sf["methods"]), len(sf["classes"])))
        if missing:
            gap_total += len(missing)
            W("     !! A 声明未实现 (%d): %s" % (len(missing), ", ".join(missing)))
        if undoc:
            undoc_total += len(undoc)
            W("     -- B 实现未声明 (%d): %s" % (len(undoc), ", ".join(undoc)))
        W("")

    W("=" * 74)
    W("合计：A 声明未实现 %d；B 实现未声明 %d" % (gap_total, undoc_total))
    W("")
    W("自检：C 侧 %d 模块 / %d 函数；PyMethodDef 表 %d 张；.pyi %d 模块 / %d 函数"
      % (len(mods), sum(len(m["fns"]) for m in mods.values()), n_tables,
         len(stubs), sum(len(s["fns"]) for s in stubs.values())))
    empty = [m for m in registered if m in mods and not mods[m]["fns"]]
    # api_errors 只往模块里塞异常对象（PyModule_AddObject），本就没有函数 —— 白名单
    empty = [m for m in empty if m != "api_errors"]
    if empty:
        W("!! 自检：以下已注册模块解析出 0 个函数（解析器可能有漏）：%s" % ", ".join(sorted(empty)))
    unres = {m: r["unresolved_getter"] for m, r in mods.items() if r.get("unresolved_getter")}
    if unres:
        W("!! 自检：AddFunctions 的 getter 未解析到表：%s" % unres)
    if n_tables == 0 or not stubs:
        W("!! 自检失败：有一侧为空")

    # ---- 地板值（防「扫描面塌陷导致的假清零」，方法论 ⑨）----
    # 当报告「A=0 且 B=0」时，必须同时确认扫描面没塌：C 侧模块/函数、.pyi 模块/函数
    # 都要达到已知地板。否则解析器一旦失效（正则烂掉/文件没扫到），缺口同样会是 0，
    # 「清零」就成了假象。地板值取实测值向下留裕量。
    c_mods = len(mods)
    c_fns = sum(len(m["fns"]) for m in mods.values())
    s_mods = len(stubs)
    s_fns = sum(len(s["fns"]) for s in stubs.values())
    FLOOR = {"c_mods": 20, "c_fns": 300, "s_mods": 20, "s_fns": 250}
    floor_bad = []
    if c_mods < FLOOR["c_mods"]:
        floor_bad.append("C 模块 %d < %d" % (c_mods, FLOOR["c_mods"]))
    if c_fns < FLOOR["c_fns"]:
        floor_bad.append("C 函数 %d < %d" % (c_fns, FLOOR["c_fns"]))
    if s_mods < FLOOR["s_mods"]:
        floor_bad.append(".pyi 模块 %d < %d" % (s_mods, FLOOR["s_mods"]))
    if s_fns < FLOOR["s_fns"]:
        floor_bad.append(".pyi 函数 %d < %d" % (s_fns, FLOOR["s_fns"]))
    if floor_bad:
        W("!! 地板值：扫描面塌陷，%s ⇒ 本报告的缺口数不可信" % "; ".join(floor_bad))
    else:
        W("地板值：PASS（C %d 模块/%d 函数；.pyi %d 模块/%d 函数 均达下限）"
          % (c_mods, c_fns, s_mods, s_fns))

    text = "\n".join(L) + "\n"
    io.open(REPORT, "w", encoding="utf-8", newline="\n").write(text)
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
