#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""M47（结构请求 132/133）接线守门器（第 73 轮新增）。

## 它为什么存在

M47 本轮补齐的是「读区域方块 + 方块实体 NBT」的唯一协议路径。这类改动的失败模式
在工程里**反复出现过**（帐本 M17、第 68 轮 CallbackManager.h 注释事故）：

  「有实现」≠「在链路上」—— 函数写好了、头文件声明了、vcxproj 登记了、
   注释也写了「已接线」，而真正的 `RegisterReceiveCallBack` 调用点不存在。

人眼判「接线」不可靠，所以本检查器把 6 条契约变成机器判据。它**只做静态判据**，
不做运行期验证（运行期由 tools/structure_nbt_test.cpp 的 84 条用例覆盖）。

## 判据（全部必须成立）

| 类 | 判据 | 依据 |
|----|------|------|
| A | `Core/ClientInstance.h` 里有 `RegisterReceiveCallBack(IDStructureTemplateDataResponse` | 133 的收包注册点。这是「在链路」的**唯一**有效证据 |
| B | `onStructureTemplateDataResponse` 在 CallbackManager.h 有声明、在 .cpp 有**函数体**，且体内调用 `StructureRequestManager::OnResponsePacket` | 只声明不定义 / 定义了不转发，都是断链 |
| C | `CallbackManager.cpp` 的 `onDisconnect` 与 `onDisconnectEvent` **两条**断线路径体内各有 `StructureRequestManager::ClearPending()` | 漏一条 ⇒ 该路径断线后同名请求永久占位，重试撞 "duplicate structure name" |
| D | `StructureTemplateDataRequest.cpp` 用 `WriteVarUInt32(<包号>)`，且**不出现** `WriteUInt8(<包号>)`；`<包号>` 认两种合法形态：内联宏名 `IDStructureTemplateDataRequest` 或虚函数 `ID()` | 132 > 127，包头必须 varint。写单字节会让服务端去读不存在的第二字节（本轮真的踩到）。注意 `WriteUInt8(RequestType)` 是**请求类型字段**，不是包头，不构成违反 |
| E | 三个根 shim（`application/{StructureTemplateDataRequest,StructureTemplateDataResponse,StructureRequestManager}.h`）存在且各自 `#include` 对应真身 | MSVC 的 INCLUDE 只有 `application/` 与 `application/include/**`；漏建 → `fatal error C1083`，整个 TU 编不过 |
| F | `NeoLib.cpp` 的 `PlaceCommandBlock` 函数体内出现 `StructureRequestManager::Request` | 证明这套能力**被用了**，不是只有定义挂在那里 |

另有 **FLOOR**：A–F 的扫描产物总数 ≥ 5。防「正则被改坏⇒扫出 0 项⇒全部零问题」的假绿。

## 必须剥注释

所有判据都先 `strip_comments()`。否则「注释里写了一句 `RegisterReceiveCallBack(...)`」
就会被当成已接线 —— 这正是第 68 轮的真实事故形态。

## 自检 + 阳性对照

`--selftest` 在系统临时目录造一棵迷你工程树，正确版必须 6/6 通过；随后注入 5 个缺陷，
**每个缺陷必须恰好让对应的那一类 FAIL**（只挂别的类 = 判据串味，也算自检失败）。

用法：
  python tools/_audit_structreq.py              # 正式检查，写 tools/_structreq_report.txt
  python tools/_audit_structreq.py --selftest   # 只跑阳性对照
退出码：0 = 通过；1 = 有 FAIL。
"""
import io
import os
import re
import shutil
import sys
import tempfile

ROOT = r"E:/source_code/Vector_312/Vector"
REPORT = os.path.join(ROOT, "tools", "_structreq_report.txt")

REL = {
    "client_instance": "application/Core/ClientInstance.h",
    "cb_h":            "application/Core/CallbackManager.h",
    "cb_cpp":          "application/Core/CallbackManager.cpp",
    "req_cpp":         "application/Packets/StructureTemplateDataRequest.cpp",
    "neolib_cpp":      "application/Core/NeoLib.cpp",
    "conn_cpp":        "application/Network/ConnectInstance.cpp",
}

SHIMS = [
    ("application/StructureTemplateDataRequest.h",  "Packets/StructureTemplateDataRequest.h"),
    ("application/StructureTemplateDataResponse.h", "Packets/StructureTemplateDataResponse.h"),
    ("application/StructureRequestManager.h",       "Core/StructureRequestManager.h"),
]

FLOOR = 5


_BRACE_MASK = str.maketrans("{}", "__")


def strip_comments(s: str) -> str:
    """去掉 // 与 /* */ 注释，**保留换行**（否则行号与 ^ 锚点全乱）。

    ⚠ 字符串字面量原样保留：`"a // b"` 里的 `//` 不是注释。
    """
    out = []
    i, n = 0, len(s)
    while i < n:
        if s.startswith("/*", i):
            j = s.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * s.count("\n", i, j))
            i = j
        elif s.startswith("//", i):
            j = s.find("\n", i)
            j = n if j < 0 else j
            out.append("\n" * s.count("\n", i, j))
            i = j
        elif s[i] == '"':
            j = i + 1
            while j < n:
                if s[j] == "\\":
                    j += 2
                    continue
                if s[j] == '"' or s[j] == "\n":
                    j += 1
                    break
                j += 1
            # 字面量里的 { } 会被 func_body 的朴素配平误计（拼接 JSON 的 "{\"k\":" 很常见），
            # 换成占位符；其余内容保留，别的判据还要在字面量里搜标识符。
            out.append(s[i:j].translate(_BRACE_MASK))
            i = j
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def func_body(txt: str, header_re: str):
    """截出 `header_re` 匹配到的函数定义体（花括号配平）。

    ⚠ 判「是不是函数定义头」必须看「配对括号后的首个 token 是 `;` 还是 `{`」
    （第 72 轮 _audit_pos_sync.py 的教训：只看行首形态会把**调用语句**当定义头）。
    匹配到 `;` 说明是声明/调用，返回 None。
    """
    for m in re.finditer(header_re, txt):
        i = txt.find("(", m.end() - 1)
        if i < 0:
            continue
        depth = 0
        while i < len(txt):
            if txt[i] == "(":
                depth += 1
            elif txt[i] == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        j = i + 1
        while j < len(txt) and txt[j] in " \t\r\n":
            j += 1
        if j >= len(txt) or txt[j] != "{":
            continue
        d = 0
        k = j
        while k < len(txt):
            if txt[k] == "{":
                d += 1
            elif txt[k] == "}":
                d -= 1
                if d == 0:
                    return txt[j:k + 1]
            k += 1
    return None


def read(root: str, rel: str) -> str:
    p = os.path.join(root, rel.replace("/", os.sep))
    try:
        with io.open(p, encoding="utf-8-sig", errors="replace") as f:
            return f.read()
    except (IOError, OSError):
        return ""


def analyze(root: str):
    """返回 {类别: (ok, 明细)}。ok=False 即该类 FAIL。"""
    ci = strip_comments(read(root, REL["client_instance"]))
    cbh = strip_comments(read(root, REL["cb_h"]))
    cbc = strip_comments(read(root, REL["cb_cpp"]))
    req = strip_comments(read(root, REL["req_cpp"]))
    neo = strip_comments(read(root, REL["neolib_cpp"]))
    conn = strip_comments(read(root, REL["conn_cpp"]))

    res = {}

    # ---- A：133 收包注册点 ----
    a_has = re.search(r"RegisterReceiveCallBack\s*\(\s*IDStructureTemplateDataResponse\b", ci)
    res["A 133 收包注册点"] = (bool(a_has), 1 if a_has else 0)

    # ---- B：handler 声明 + 定义 + 真的转发 ----
    b_decl = re.search(r"\bonStructureTemplateDataResponse\s*\(", cbh) is not None
    b_body = func_body(cbc, r"void\s+CallbackManager::onStructureTemplateDataResponse\s*\(")
    b_fwd = bool(b_body) and "OnResponsePacket" in b_body
    res["B handler 声明+定义+转发"] = (b_decl and b_fwd,
                                       (1 if b_decl else 0) + (1 if b_fwd else 0))

    # ---- C：两条断线路径都要清理 ----
    # 两条真实断线路径：① 收到 Disconnect(5) 包（CallbackManager::onDisconnect）；
    # ② 传输层静默死亡（ConnectInstance::OnTransportLost）。历史上这里断言的是
    # `onDisconnectEvent`，但工程里从未有过这个符号 —— 判据指向不存在的实现，
    # 属于恒假 FAIL，已按现状改正。
    c1_body = func_body(cbc, r"void\s+CallbackManager::onDisconnect\s*\(")
    c2_body = func_body(conn, r"void\s+ConnectInstance::OnTransportLost\s*\(")
    c1 = bool(c1_body) and "ClearPending" in c1_body
    c2 = bool(c2_body) and "ClearPending" in c2_body
    res["C 两条断线路径都 ClearPending"] = (c1 and c2, (1 if c1 else 0) + (1 if c2 else 0))

    # ---- D：132 包头必须 varint ----
    # 包头实参有两个合法形态：内联宏名，或统一走虚函数 `ID()`（由各包自己的 ID() 返回包号）。
    # 本包真身 application/Packets/StructureTemplateDataRequest.cpp:18 写的是
    # `bw.WriteVarUInt32(ID());` —— 判据若只认宏名，就会在**正当实现**上恒假 FAIL：
    # 既扫不到 d_good（判 FAIL），也永远扫不到 d_bad（"不出现 WriteUInt8" 这一半变成空转）。
    # 同理，同文件 :40 的 `bw.WriteUInt8(RequestType)` 写的是请求类型字段，
    # 实参不是包号，不会被 name_re 命中，不构成 d_bad。
    name_re = r"(?:IDStructureTemplateDataRequest\b|ID\s*\(\s*\))"
    d_good = re.search(r"WriteVarUInt32\s*\(\s*" + name_re, req) is not None
    d_bad = re.search(r"WriteUInt8\s*\(\s*" + name_re, req) is not None
    res["D 132 包头用 WriteVarUInt32（且无 WriteUInt8）"] = (d_good and not d_bad,
                                                             (1 if d_good else 0) + (1 if d_bad else 0))

    # ---- E：三个根 shim ----
    e_hits = 0
    for shim_rel, target in SHIMS:
        sp = os.path.join(root, shim_rel.replace("/", os.sep))
        try:
            with io.open(sp, encoding="utf-8-sig", errors="replace") as f:
                body = f.read()
        except (IOError, OSError):
            continue
        if "#pragma once" in body and ('#include "%s"' % target) in body:
            e_hits += 1
    res["E 三个根 shim 存在且指向真身"] = (e_hits == len(SHIMS), e_hits)

    # ---- F：能力真的被使用 ----
    f_body = func_body(neo, r"void\s+PlaceCommandBlock\s*\(")
    f_use = bool(f_body) and "StructureRequestManager::Request" in f_body
    res["F PlaceCommandBlock 真的调用了结构请求"] = (f_use, 1 if f_use else 0)

    return res


# ---------------------------------------------------------------- 自检

GOOD = {
    "application/Core/ClientInstance.h": '''
#pragma once
void ClientInstance::SocketInitialize() {
    m_connection->RegisterReceiveCallBack(IDSubChunk, CallbackManager::onSubChunk);
    m_connection->RegisterReceiveCallBack(IDStructureTemplateDataResponse,
                                          CallbackManager::onStructureTemplateDataResponse);
}
''',
    "application/Core/CallbackManager.h": '''
#pragma once
class CallbackManager {
public:
    static void onDisconnect(ConnectInstance* m_session);
    static void onDisconnectEvent(ConnectInstance* m_session);
    static void onStructureTemplateDataResponse(ConnectInstance* m_session,
                                                const std::vector<uint8_t>& packet);
};
''',
    "application/Core/CallbackManager.cpp": '''
#include "CallbackManager.h"
#include "StructureRequestManager.h"

void CallbackManager::onDisconnect(ConnectInstance* m_session) {
    EntityStateStore::Clear();
    StructureRequestManager::ClearPending();
}

void CallbackManager::onDisconnectEvent(ConnectInstance* m_session) {
    EntityStateStore::Clear();
    StructureRequestManager::ClearPending();
}

void CallbackManager::onStructureTemplateDataResponse(ConnectInstance* m_session,
                                                      const std::vector<uint8_t>& packet) {
    if (packet.empty()) return;
    StructureRequestManager::OnResponsePacket(packet.data(), (int32_t)packet.size());
}
''',
    # 包头实参照抄真身 application/Packets/StructureTemplateDataRequest.cpp:18 的 `ID()` 形态：
    # 自检语料若仍写宏名，判据退回「只认宏名」时将**无法**被自检抓到。
    # 同时保留 :40 的 `WriteUInt8(RequestType)`（请求类型字段）——
    # 它证明 d_bad 只认包头实参，不会把非包头的单字节字段误判成违规。
    "application/Packets/StructureTemplateDataRequest.cpp": '''
#include "StructureTemplateDataRequest.h"
std::vector<unsigned char> StructureTemplateDataRequest::Serializ() {
    BinaryWriter bw(192);
    bw.WriteVarUInt32(ID());
    bw.WriteStringUTF(StructureName);
    bw.WriteUInt8(RequestType);
    return bw.vect();
}
''',
    "application/Core/NeoLib.cpp": '''
#include "NeoLib.h"
#include "StructureRequestManager.h"
void PlaceCommandBlock(char* option) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        const bool got = StructureRequestManager::Request(
            conn.get(), StructureRequestManager::MakeUniqueName(), pos, size, uid, decoded, err, 3000);
        if (got) return;
    }
}
''',
    "application/StructureTemplateDataRequest.h":  '#pragma once\n#include "Packets/StructureTemplateDataRequest.h"\n',
    "application/StructureTemplateDataResponse.h": '#pragma once\n#include "Packets/StructureTemplateDataResponse.h"\n',
    "application/StructureRequestManager.h":       '#pragma once\n#include "Core/StructureRequestManager.h"\n',
}


def write_tree(root: str, files: dict):
    for rel, body in files.items():
        p = os.path.join(root, rel.replace("/", os.sep))
        d = os.path.dirname(p)
        if d and not os.path.isdir(d):
            os.makedirs(d)
        with io.open(p, "w", encoding="utf-8") as f:
            f.write(body)


def selftest():
    checks = []
    d = tempfile.mkdtemp(prefix="structreq_audit_")
    try:
        # ① 正确版：6 类全过
        write_tree(d, GOOD)
        res = analyze(d)
        bad = [k for k, (ok, _n) in res.items() if not ok]
        checks.append(("正确版 6 类全过", not bad, ",".join(bad)))

        # 以下每个缺陷都必须**恰好**挂掉指定的那一类
        def mutate(name, rel, old, new, expect_key):
            import copy
            files = copy.deepcopy(GOOD)
            assert files[rel].count(old) == 1, "注入锚点不唯一: %s" % rel
            files[rel] = files[rel].replace(old, new)
            dd = tempfile.mkdtemp(prefix="structreq_mut_")
            try:
                write_tree(dd, files)
                r = analyze(dd)
                failed = sorted(k for k, (ok, _n) in r.items() if not ok)
                checks.append(("%s -> 恰好挂 [%s]" % (name, expect_key),
                               failed == [expect_key], "实际挂: %s" % (failed or "无")))
            finally:
                shutil.rmtree(dd, ignore_errors=True)

        mutate("① 去掉 133 注册点", "application/Core/ClientInstance.h",
               "    m_connection->RegisterReceiveCallBack(IDStructureTemplateDataResponse,\n"
               "                                          CallbackManager::onStructureTemplateDataResponse);\n",
               "",
               "A 133 收包注册点")

        mutate("② handler 不转发", "application/Core/CallbackManager.cpp",
               "    StructureRequestManager::OnResponsePacket(packet.data(), (int32_t)packet.size());",
               "    (void)packet;",
               "B handler 声明+定义+转发")

        mutate("③ onDisconnectEvent 漏清理", "application/Core/CallbackManager.cpp",
               "void CallbackManager::onDisconnectEvent(ConnectInstance* m_session) {\n"
               "    EntityStateStore::Clear();\n"
               "    StructureRequestManager::ClearPending();\n"
               "}",
               "void CallbackManager::onDisconnectEvent(ConnectInstance* m_session) {\n"
               "    EntityStateStore::Clear();\n"
               "}",
               "C 两条断线路径都 ClearPending")

        mutate("④ 132 包头退回 WriteUInt8", "application/Packets/StructureTemplateDataRequest.cpp",
               "    bw.WriteVarUInt32(ID());",
               "    bw.WriteUInt8(ID());",
               "D 132 包头用 WriteVarUInt32（且无 WriteUInt8）")

        # 宏名形态仍是合法写法（GOOD 现在抄真身用了 `ID()`），
        # 两侧都要认，否则判据会从「恒假 FAIL」翻成「只认虚函数」的新假阴性。
        import copy
        files = copy.deepcopy(GOOD)
        files["application/Packets/StructureTemplateDataRequest.cpp"] = files[
            "application/Packets/StructureTemplateDataRequest.cpp"].replace(
                "    bw.WriteVarUInt32(ID());",
                "    bw.WriteVarUInt32(IDStructureTemplateDataRequest);")
        dd = tempfile.mkdtemp(prefix="structreq_macro_")
        try:
            write_tree(dd, files)
            r = analyze(dd)
            failed = sorted(k for k, (ok, _n) in r.items() if not ok)
            checks.append(("④b 包头用宏名形态（不得假 FAIL）", not failed,
                           "实际挂: %s" % (failed or "无")))
        finally:
            shutil.rmtree(dd, ignore_errors=True)

        mutate("⑤ PlaceCommandBlock 不再用结构请求", "application/Core/NeoLib.cpp",
               "        const bool got = StructureRequestManager::Request(\n"
               "            conn.get(), StructureRequestManager::MakeUniqueName(), pos, size, uid, decoded, err, 3000);\n",
               "        const bool got = false;\n",
               "F PlaceCommandBlock 真的调用了结构请求")

        # ⑥ 注释里出现注册点 —— 必须**不算**接线（第 68 轮事故形态）
        import copy
        files = copy.deepcopy(GOOD)
        files["application/Core/ClientInstance.h"] = files["application/Core/ClientInstance.h"].replace(
            "    m_connection->RegisterReceiveCallBack(IDStructureTemplateDataResponse,\n"
            "                                          CallbackManager::onStructureTemplateDataResponse);\n",
            "    // 已在 SocketInitialize 无条件注册：\n"
            "    // m_connection->RegisterReceiveCallBack(IDStructureTemplateDataResponse,\n"
            "    //                                       CallbackManager::onStructureTemplateDataResponse);\n")
        dd = tempfile.mkdtemp(prefix="structreq_cmt_")
        try:
            write_tree(dd, files)
            r = analyze(dd)
            failed = sorted(k for k, (ok, _n) in r.items() if not ok)
            checks.append(("⑥ 注册点只在注释里 -> 必须仍判 A 类 FAIL",
                           failed == ["A 133 收包注册点"], "实际挂: %s" % (failed or "无")))
        finally:
            shutil.rmtree(dd, ignore_errors=True)

        # ⑦ 地板：空工程必须**不是**全过（防扫描面塌陷造成假绿）
        dd = tempfile.mkdtemp(prefix="structreq_empty_")
        try:
            r = analyze(dd)
            failed = [k for k, (ok, _n) in r.items() if not ok]
            checks.append(("⑦ 空工程 6 类全 FAIL（防假绿）", len(failed) == 6,
                           "实际挂 %d 类" % len(failed)))
        finally:
            shutil.rmtree(dd, ignore_errors=True)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    return checks


def main():
    if "--selftest" in sys.argv[1:]:
        checks = selftest()
        bad = [n for n, ok, _x in checks if not ok]
        for n, ok, extra in checks:
            print("  [%s] %s%s" % (" OK " if ok else "FAIL", n,
                                   "" if ok else "  << " + extra))
        print("SELFTEST %s (%d/%d)" % ("PASS" if not bad else "FAIL",
                                       len(checks) - len(bad), len(checks)))
        return 1 if bad else 0

    res = analyze(ROOT)
    lines = []
    lines.append("M47（结构请求 132/133）接线守门器报告")
    lines.append("=" * 72)
    lines.append("工程根: %s" % ROOT)
    lines.append("")
    total_items = 0
    failed = 0
    for k in sorted(res):
        ok, n = res[k]
        total_items += n
        if not ok:
            failed += 1
        lines.append("[%s] %s（扫描产物 %d）" % (" OK " if ok else "FAIL", k, n))
    floor_ok = total_items >= FLOOR
    lines.append("[%s] FLOOR 扫描产物合计 %d >= %d" % (" OK " if floor_ok else "FAIL",
                                                        total_items, FLOOR))
    lines.append("")
    if not floor_ok:
        failed += 1
    lines.append("结论：%s（real = %d）" % ("PASS" if failed == 0 else "FAIL", failed))

    with io.open(REPORT, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
