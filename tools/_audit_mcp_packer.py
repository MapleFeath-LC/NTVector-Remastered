#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
MCP 打包器（pack_mcp）C++ 化落点守门器（#25）。

## 它为什么存在

真身 `source/init.py` 的 MCP 打包段（第 99-454 行）已成建制迁到 C++：

    neox_hash / _to_signed32            -> Core/MCPHash.h（NeoXHash::StringIDLegacy）
    _init_rotor / encode_mcs /
    encode_redirect_mcs                 -> Core/McpPacker.h 的编码器
    pack_mcp                            -> McpPacker::BuildLayout / PackFromMarshaled
    _do_mcp_compile / _compile_or_cache -> McpPacker::RunFromCommandLine（IO 层）
    宿主 `--do_main mcp_compile`         -> HostMain::Dispatch -> McpPacker::RunFromCommandLine

迁移后的落点：

    Core/McpPacker.h    纯逻辑：.mcp 头/目录表/文件表布局、rotor、zlib、重定向编码
    Core/McpPacker.cpp  IO 薄壳：编译 .py -> marshal、文件系统遍历、增量缓存、写盘
    Core/HostMain.h/.cpp 宿主 --do_main 派发表（reload / mod_reload / mcp_compile）
    application.cpp      --do_main 分支的唯一接线点

⚠️ 这条链路**没有任何运行时断言**：一旦有人把接线删掉、把 .mcp 魔数/头长改掉、
   把 rotor 三段常量抄错、把 list.sort 换成不稳定的排序、把 redirect 头异或常量改错，
   程序照常构建、照常启动，只是**打包出的 .mcp 客户端解不开 / 加载顺序漂移**。
   所以必须有静态守门器。

## 判据（全部在**剥注释后**的文本上匹配 —— 注释里满是这些标识符，不剥必假阳性）

  A. WIRED     —— HostMain::Dispatch 必须接 reload / mod_reload -> ReloadAllPlugins，
                  mcp_compile -> McpPacker::RunFromCommandLine + std::exit(rc)；
                  application.cpp 的 --do_main 分支必须 `if (!HostMain::Dispatch(...))`。
  B. FORMAT    —— .mcp 魔数 0x4B50434D / 头长 24 / `_link.ilk` / `vanilla.mcp`；
                  编码器齐备（EncodeMcs / EncodeRedirectMcs / ZlibCompressDefault /
                  ToSigned32 / PackRotorKey）；关键常量（redirect 头异或 1966019809、
                  Z_DEFAULT_COMPRESSION、rotor 三段）在场；布局用 std::stable_sort
                  （Python list.sort 是稳定排序，换成 std::sort 会让同名键顺序漂移）。
  C. LAYERING  —— McpPacker.h 不得引 Python.h / <filesystem>
                  （分层被破坏后对照实验就编译不了，可测性随之丧失）。
  D. HARNESS   —— 对照实验四件套齐备，且变异体编译的 -I 顺序正确
                  （`-I "$MUT_DIR"` 必须排在 `-I application` 之前；顺序反了
                   阳性对照会「恒过」而毫无告警），并确实编译了 zlib 源对象。

## 自检 + 阳性对照

`--selftest` 用真实语料当基线（必须 0 FAIL），再逐条注入变异，每条必须被抓到。
任一变异逃逸 ⇒ 本检查器不可信，退出码非 0。
"""
import io
import os
import re
import sys

ROOT = r"E:/source_code/Vector_312/Vector"
APP = os.path.join(ROOT, "application")
TOOLS = os.path.join(ROOT, "tools")

F_APP_CXX = "application.cpp"
F_HOST_CPP = "Core/HostMain.cpp"
F_HOST_H = "Core/HostMain.h"
F_PACK_H = "Core/McpPacker.h"
F_PACK_CPP = "Core/McpPacker.cpp"
KEY_FILES = [F_APP_CXX, F_HOST_CPP, F_HOST_H, F_PACK_H, F_PACK_CPP]
FLOOR_KEY_FILES = 4


def strip_comments(src):
    """剥 // 行注释与 /* */ 块注释。注释里满是这些标识符，不剥必假阳性。"""
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return "\n".join(out)


def read(rel):
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8", errors="replace").read()
    except OSError:
        return None


def read_tool(name):
    try:
        return io.open(os.path.join(TOOLS, name), encoding="utf-8", errors="replace").read()
    except OSError:
        return None


def strip_shell_comments(src):
    """剥 shell 的 `#` 行注释（脚本头注释里也写着 `-I application` 的说明）。"""
    return "\n".join(line.split("#", 1)[0] for line in src.splitlines())


def mut_then_inc_order_ok(tsh):
    """判「变异体那条命令行里，-I $MUT_DIR 排在 -I application 之前」。

    ⚠ 必须在**变异命令行内部**判：脚本里另有「编译被测驱动」那条命令也含
      `-I application`，若在全文范围找，会拿它当参照点而永远判错。
    """
    lines = strip_shell_comments(tsh).splitlines()
    for idx, line in enumerate(lines):
        if "MUT_DIR" not in line or "-I" not in line:
            continue
        cmd = line
        j = idx
        while cmd.rstrip().endswith("\\") and j + 1 < len(lines):
            j += 1
            cmd += "\n" + lines[j]
        i_mut = cmd.find('"$MUT_DIR"')
        if i_mut < 0:
            i_mut = cmd.find("MUT_DIR")
        i_inc = cmd.find("-I application")
        if i_inc < 0:
            i_inc = cmd.find('"${INC_COMMON[@]}"')
        if i_mut < 0 or i_inc < 0:
            return None
        return i_mut < i_inc
    return None


# ---------------------------------------------------------------- 判据

def scan(sources):
    findings = []
    stats = {"key_files_hit": 0, "checks": 0}

    for k in KEY_FILES:
        if sources.get(k):
            stats["key_files_hit"] += 1

    app = strip_comments(sources.get(F_APP_CXX) or "")
    host = strip_comments(sources.get(F_HOST_CPP) or "")
    # 头部说明**就在注释里**，故这一份不剥注释（其它判据都不看 host_h）。
    host_h = sources.get(F_HOST_H) or ""
    pack_h = strip_comments(sources.get(F_PACK_H) or "")
    pack_cpp = strip_comments(sources.get(F_PACK_CPP) or "")

    # ---- A. --do_main 接线 ----
    stats["checks"] += 1
    if not re.search(r'name\s*==\s*"reload"\s*\|\|\s*name\s*==\s*"mod_reload"', host):
        findings.append(("FAIL", F_HOST_CPP, 0,
                         'HostMain 未同时匹配 "reload" / "mod_reload" '
                         "（真身两者注册同一 _on_reload）"))
    if not re.search(r"PluginManager::ReloadAllPlugins\s*\(", host):
        findings.append(("FAIL", F_HOST_CPP, 0,
                         "reload 分支未调 PluginManager::ReloadAllPlugins()"))
    if not re.search(r'name\s*==\s*"mcp_compile"', host):
        findings.append(("FAIL", F_HOST_CPP, 0,
                         'HostMain 未匹配 "mcp_compile" 内核事件'))
    if not re.search(r"McpPacker::RunFromCommandLine\s*\(\s*argv\s*\)", host):
        findings.append(("FAIL", F_HOST_CPP, 0,
                         "mcp_compile 分支未调 McpPacker::RunFromCommandLine(argv)"))
    if not re.search(r"std::exit\s*\(\s*rc\s*\)", host):
        findings.append(("FAIL", F_HOST_CPP, 0,
                         "mcp_compile 分支未 std::exit(rc) —— 真身 sys.exit 语义丢失，"
                         "进程会落回 WaitForever 永不返回"))

    if not re.search(r"if\s*\(\s*!\s*HostMain::Dispatch\s*\(", app):
        findings.append(("FAIL", F_APP_CXX, 0,
                         "application.cpp 的 --do_main 分支未接 HostMain::Dispatch "
                         "⇒ 原生 reload / mcp_compile 永不触发（零调用点）"))
    if not re.search(r'trigger\s*\(\s*event_name\s*\)', app):
        findings.append(("FAIL", F_APP_CXX, 0,
                         "--do_main 分支缺少 engine.trigger(event_name) 回退 ⇒ "
                         "宿主自定义事件全部丢失"))
    if not re.search(r'#\s*include\s*"HostMain\.h"', app):
        findings.append(("FAIL", F_APP_CXX, 0, "application.cpp 未 include HostMain.h"))
    for fn in ("reload", "mod_reload", "mcp_compile"):
        if ('"%s"' % fn) not in host_h:
            findings.append(("WARN", F_HOST_H, 0,
                             "HostMain.h 头部说明未覆盖内核事件 %s（文档与实现可能脱节）" % fn))

    # ---- B. .mcp 格式常量与编码器 ----
    stats["checks"] += 1
    if not re.search(r"kMcpkSig\s*=\s*0x4B50434D", pack_h):
        findings.append(("FAIL", F_PACK_H, 0, ".mcp 魔数 kMcpkSig 不是 0x4B50434D"))
    if not re.search(r"kHeaderSize\s*=\s*24\b", pack_h):
        findings.append(("FAIL", F_PACK_H, 0, ".mcp 头长 kHeaderSize 不是 24"))
    if '"_link.ilk"' not in pack_h:
        findings.append(("FAIL", F_PACK_H, 0, "链接表名 `_link.ilk` 不在场"))
    if '"vanilla.mcp"' not in pack_h:
        findings.append(("FAIL", F_PACK_H, 0, "核心包名 `vanilla.mcp` 不在场"))

    for fn in ("EncodeMcs", "EncodeRedirectMcs", "ZlibCompressDefault",
               "ToSigned32", "PackRotorKey", "BuildLayout", "PackFromMarshaled"):
        if not re.search(r"\b%s\s*\(" % fn, pack_h):
            findings.append(("FAIL", F_PACK_H, 0, "McpPacker.h 缺少 %s()" % fn))
    if not re.search(r"\bRunFromCommandLine\s*\(", pack_h):
        findings.append(("FAIL", F_PACK_H, 0, "McpPacker.h 缺少 RunFromCommandLine 声明"))

    # 关键协议常量
    if "1966019809" not in pack_h:
        findings.append(("FAIL", F_PACK_H, 0,
                         "redirect 头异或常量 1966019809 不在场"))
    if "Z_DEFAULT_COMPRESSION" not in pack_h:
        findings.append(("FAIL", F_PACK_H, 0,
                         "zlib 压缩级别未用 Z_DEFAULT_COMPRESSION（真身 level=-1）"))
    for seg, why in (("jdh52ogodc3sk", "dn"), ("=dsieq:", "dt"), ("o=2v3!", "df")):
        if seg not in pack_h:
            findings.append(("FAIL", F_PACK_H, 0,
                             "pack router 密钥段 %s（%s）不在场" % (seg, why)))
    if len(re.findall(r"std::stable_sort\s*\(", pack_h)) < 2:
        findings.append(("FAIL", F_PACK_H, 0,
                         "布局未用 std::stable_sort（目录表 + 文件表各需一处）—— "
                         "Python list.sort 是稳定排序，换 std::sort 会让同名键顺序漂移"))

    # ---- IO 层落点 ----
    stats["checks"] += 1
    if not re.search(r"\bint\s+RunFromCommandLine\s*\(", pack_cpp):
        findings.append(("FAIL", F_PACK_CPP, 0,
                         "McpPacker.cpp 缺少 RunFromCommandLine 定义"))
    for opt in ('"--sign"', '"--cache_dir"', '"--rebuild"', '"--no_cache"'):
        if opt not in pack_cpp:
            findings.append(("WARN", F_PACK_CPP, 0,
                             "RunFromCommandLine 未解析命令行选项 %s" % opt))

    # ---- C. 分层（纯逻辑层不得引 Python / 文件系统）----
    stats["checks"] += 1
    for bad, why in ((r'#\s*include\s*[<"]Python\.h[>"]', "引入了 Python.h"),
                     (r"#\s*include\s*<filesystem>", "引入了 <filesystem>")):
        if re.search(bad, pack_h):
            findings.append(("FAIL", F_PACK_H, 0,
                             "McpPacker.h %s —— 分层被破坏，对照实验将无法独立编译" % why))

    # ---- D. 对照实验齐备 + 变异 -I 顺序 ----
    stats["checks"] += 1
    for fn in ("mcp_packer_equiv_test.sh", "mcp_packer_equiv_check.cpp",
               "_gen_mcp_packer_cases.py", "_mcp_packer_cases.inc"):
        if read_tool(fn) is None:
            findings.append(("FAIL", "tools/" + fn, 0, "对照实验文件缺失"))
    tsh = read_tool("mcp_packer_equiv_test.sh") or ""
    if tsh:
        ord_ok = mut_then_inc_order_ok(tsh)
        if ord_ok is None:
            findings.append(("FAIL", "tools/mcp_packer_equiv_test.sh", 0,
                             "无法判定 -I \"$MUT_DIR\" 与 -I application 的先后（脚本结构变了？）"))
        elif not ord_ok:
            findings.append(("FAIL", "tools/mcp_packer_equiv_test.sh", 0,
                             "变异体编译未把 -I \"$MUT_DIR\" 排在 -I application 之前 ⇒ "
                             "阳性对照会恒过（第 88 轮踩过的坑）"))
        if not re.search(r"cmp\s+-s\s+application/Core/McpPacker\.h", tsh):
            findings.append(("FAIL", "tools/mcp_packer_equiv_test.sh", 0,
                             "阳性对照缺少『cmp 证明变异副本确与真身不同』这一条"))
        if not re.search(r"gcc\s+-c\b", strip_shell_comments(tsh)):
            findings.append(("FAIL", "tools/mcp_packer_equiv_test.sh", 0,
                             "未以源码形式编译 zlib 对象（compress2 链接不到）"))

    return findings, stats


# ---------------------------------------------------------------- 变异（阳性对照）

def _mutations(sources):
    def with_(k, t):
        s = dict(sources); s[k] = t; return s

    app = sources.get(F_APP_CXX) or ""
    host = sources.get(F_HOST_CPP) or ""
    pack_h = sources.get(F_PACK_H) or ""
    pack_cpp = sources.get(F_PACK_CPP) or ""
    muts = []

    muts.append(("A1 HostMain 去掉 reload 分支",
                 with_(F_HOST_CPP, host.replace(
                     'name == "reload" || name == "mod_reload"',
                     'name == "reloadX" || name == "mod_reload"', 1))))
    muts.append(("A2 HostMain 去掉 mcp_compile 分支",
                 with_(F_HOST_CPP, host.replace('name == "mcp_compile"',
                                                'name == "mcp_compileX"', 1))))
    muts.append(("A3 HostMain 去掉 std::exit(rc)",
                 with_(F_HOST_CPP, host.replace("std::exit(rc);", "(void)rc;", 1))))
    # 变异锚点必须是源码里的真实串：本仓 application.cpp 的实参表是三元的
    # （event_name, Params::params, &host_exit_code），早先按二参形态写，
    # str.replace 一次都没命中 ⇒ 语料没被改动，「去掉接线」这条阳性对照恒过（假绿）。
    muts.append(("A4 application.cpp 去掉 Dispatch 接线",
                 with_(F_APP_CXX, app.replace(
                     "if (!HostMain::Dispatch(event_name, Params::params, &host_exit_code))",
                     "if (true)", 1))))

    muts.append(("B1 改 .mcp 魔数",
                 with_(F_PACK_H, pack_h.replace("0x4B50434Du", "0x4B50434Eu"))))
    muts.append(("B2 改头长 24 -> 20",
                 with_(F_PACK_H, pack_h.replace("kHeaderSize = 24", "kHeaderSize = 20"))))
    muts.append(("B3 改 redirect 头异或常量",
                 with_(F_PACK_H, pack_h.replace("1966019809", "1966019810"))))
    muts.append(("B4 改 rotor 密钥首段",
                 with_(F_PACK_H, pack_h.replace("jdh52ogodc3sk", "jdh52ogodc3sl"))))
    muts.append(("B5 stable_sort 退化为 sort",
                 with_(F_PACK_H, pack_h.replace("std::stable_sort", "std::sort"))))
    muts.append(("B6 EncodeMcs 改名",
                 with_(F_PACK_H, pack_h.replace("EncodeMcs", "EncodeMcsX"))))
    muts.append(("B7 RunFromCommandLine 定义被移除",
                 with_(F_PACK_CPP, pack_cpp.replace("int RunFromCommandLine(",
                                                    "int RunFromCommandLineDisabled("))))

    muts.append(("C1 McpPacker.h 塞 Python.h",
                 with_(F_PACK_H, pack_h.replace("#include <string>",
                                                "#include <string>\n#include <Python.h>", 1))))

    return muts


def load_sources():
    return {k: read(k) for k in KEY_FILES}


def main():
    selftest = "--selftest" in sys.argv
    sources = load_sources()

    findings, stats = scan(sources)
    fails = [f for f in findings if f[0] == "FAIL"]
    warns = [f for f in findings if f[0] == "WARN"]

    print("scanned key files: %d/%d" % (stats["key_files_hit"], FLOOR_KEY_FILES))
    print("checks: %d" % stats["checks"])
    if stats["key_files_hit"] < FLOOR_KEY_FILES:
        print("FAIL 关键文件命中不足（扫描面塌了）")
        return 1

    for lvl, f, ln, msg in findings:
        print("%-5s %s%s  %s" % (lvl, f, (":%d" % ln) if ln else "", msg))

    if not selftest:
        print("MCP 打包器落点一致性: FAIL=%d WARN=%d" % (len(fails), len(warns)))
        print("PASS" if not fails else "FAIL")
        return 1 if fails else 0

    ok = True
    if fails:
        print("自检失败：基线语料本应 0 FAIL，实际 %d" % len(fails))
        ok = False

    base_keys = set((f[1], f[3]) for f in fails)
    for name, mutated in _mutations(sources):
        changed = any(mutated.get(k) != sources.get(k) for k in KEY_FILES)
        if not changed:
            print("自检失败：变异『%s』未能改动语料（替换没生效）" % name)
            ok = False
            continue
        mfind, _ = scan(mutated)
        mfails = [f for f in mfind if f[0] == "FAIL"]
        fresh = [f for f in mfails if (f[1], f[3]) not in base_keys]
        if not fresh:
            print("自检失败：变异『%s』逃逸（未产生新的 FAIL）" % name)
            ok = False
        else:
            print("  变异『%s』已捕获：%s" % (name, fresh[0][3]))

    print("SELFTEST: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
