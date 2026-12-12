#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""M48（方块 NBT 写入器）接线守门器（第 74 轮新增）。

## 它为什么存在

M48 补齐的是「主动构造并写入方块实体 NBT」的能力，落点分散在**四类包 + 一层拼装 + 一层编排**
（56 / 78 / 90 / 125 / 306、`BlockNbtBuilder`、`NeoLib.cpp` 的 7 个 C API）。这类改动的失败模式
在本工程里**反复出现过**，而且每一条都「看起来很正常」：

  1. **包头写错宽度** —— 306 > 127，用 `WriteUInt8` 会截断成 50（第 73 轮真的踩到 132 的同款）。
  2. **坐标编码串味** —— `BlockCoordinates`（x zigzag32 / y varuint / z zigzag32）与
     `io.Int32`（定长小端）是两种口径；306 是工程里少见的**定长**坐标包，写成 varint 会整包错位。
  3. **字段顺序漂移** —— 125 的顺序是 page, page_count, position（**不是**「先位置后数据」）。
  4. **1.21 新增字段漏写** —— 90 的 `filtered_structure_name` 漏了会整包错位（服务端通常直接断开）。
  5. **NBT 根名写错** —— 上报形态要求**空根名**；写非空根名服务端解析不到。
  6. **同一段字段顺序两处各写一份** —— 132 与 90 共用 StructureSettings，必须单点化。
  7. **有实现但没接线** —— 这是本工程的历史高发事故（账本 M17 / 第 68 轮 CallbackManager.h）。

人眼判这些不可靠，所以本检查器把 9 条契约变成机器判据。它**只做静态判据**，
运行期由 `tools/block_nbt_test.cpp`（对照实验）覆盖。

## 判据（全部必须成立）

| 类 | 判据 |
|----|------|
| A | `PacketBase.h` 有 `IDPlayerToggleCrafterSlotRequest 306` / `IDSetPlayerInventoryOptions 307`，且**已无** `IDContainerSetSlot` / `IDSkillActivation`；`NeoLib.cpp` 的 JSON 镜像表同步为 306/307 |
| B | `PlayerToggleCrafterSlotRequest::Serializ` 用 `WriteVarUInt32(宏)`（**且无** `WriteUInt8(宏)`），坐标为 3 × `WriteInt32`（**不是** `pkt_io::WriteBlockPos`） |
| C | `LecternUpdate::Serializ` 体内 `WriteUInt8(Page)` → `WriteUInt8(PageCount)` → `WriteBlockPos` 的**次序**成立 |
| D | `StructureBlockUpdate::Serializ` 在 `StructureName` **之后**写 `FilteredStructureName`，并调用共享的 `WriteStructureSettings` |
| E | `StructureSettings.h` 里有 `WriteStructureSettings` 定义（含 `WriteVarInt64(LastEditingPlayerUniqueID)`），且 `StructureTemplateDataRequest.cpp` **也**调用它（单点化证明） |
| F | `BlockActorData::TrySerialize` 体内 `nbt::Write(NBT, std::string{}, ...)` —— **根名为空串** |
| G | 六个根 shim（`BlockActorData` / `BlockNbtBuilder` / `LecternUpdate` / `PlayerToggleCrafterSlotRequest` / `StructureBlockUpdate` / `StructureSettings`）存在且指向真身 |
| H | `NeoLib.cpp` 的 7 个 M48 C API 都有函数**定义体**；`NeoPlaceNbtBlock` 体内含四类分派（78/90/56/306）与 M47 回读调用 |
| I | `py_neolib.cpp` 有 7 个 `py_*` 绑定函数定义，方法表里有对应 7 条 |

另有 **FLOOR**：A–I 的扫描产物总数 ≥ 20。防「正则被改坏 ⇒ 扫出 0 项 ⇒ 全部零问题」的假绿。

## 必须剥注释

所有判据都先 `strip_comments()`。否则「注释里写了一句 `RegisterReceiveCallBack(...)`」或
「注释里抄了一遍线格式」就会被当成已实现 —— 这正是第 68 轮的真实事故形态。

## 自检 + 阳性对照

`--selftest` 在系统临时目录造一棵迷你工程树，正确版必须 9/9 通过；随后注入 9 个缺陷，
**每个缺陷必须恰好让对应的那一类 FAIL**（只挂别的类 = 判据串味，也算自检失败）；
最后加一条空工程地板检查。

用法：
  python tools/_audit_blocknbt.py              # 正式检查，写 tools/_blocknbt_report.txt
  python tools/_audit_blocknbt.py --selftest   # 只跑阳性对照
退出码：0 = 通过；1 = 有 FAIL。
"""
import copy
import io
import os
import re
import shutil
import sys
import tempfile

ROOT = r"E:/source_code/Vector_312/Vector"
REPORT = os.path.join(ROOT, "tools", "_blocknbt_report.txt")

REL = {
    "pktbase":  "application/Packets/PacketBase.h",
    "crafter":  "application/Packets/PlayerToggleCrafterSlotRequest.cpp",
    "lectern":  "application/Packets/LecternUpdate.cpp",
    "structblk": "application/Packets/StructureBlockUpdate.cpp",
    "settings": "application/Packets/StructureSettings.h",
    "reqcpp":   "application/Packets/StructureTemplateDataRequest.cpp",
    "blockact": "application/Packets/BlockActorData.cpp",
    "neolib":   "application/Core/NeoLib.cpp",
    "pyneolib": "application/Python/py_neolib.cpp",
}

SHIMS = [
    ("application/BlockActorData.h",              "Packets/BlockActorData.h"),
    ("application/BlockNbtBuilder.h",             "Packets/BlockNbtBuilder.h"),
    ("application/LecternUpdate.h",               "Packets/LecternUpdate.h"),
    ("application/PlayerToggleCrafterSlotRequest.h",
     "Packets/PlayerToggleCrafterSlotRequest.h"),
    ("application/StructureBlockUpdate.h",        "Packets/StructureBlockUpdate.h"),
    ("application/StructureSettings.h",           "Packets/StructureSettings.h"),
]

C_APIS = [
    "NeoWriteBlockActorNbt",
    "NeoUpdateStructureBlock",
    "NeoUpdateLectern",
    "NeoToggleCrafterSlot",
    "NeoWriteContainerItems",
    "NeoBlockNbtSchema",
    "NeoPlaceNbtBlock",
]

PY_BINDINGS = [
    ("py_block_nbt_schema",       "block_nbt_schema"),
    ("py_write_block_actor_nbt",  "write_block_actor_nbt"),
    ("py_update_structure_block", "update_structure_block"),
    ("py_update_lectern",         "update_lectern"),
    ("py_toggle_crafter_slot",    "toggle_crafter_slot"),
    ("py_write_container_items",  "write_container_items"),
    ("py_place_nbt_block",        "place_nbt_block"),
]

FLOOR = 20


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
            out.append(s[i:j])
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
    """返回 {类别: (ok, 扫描产物数)}。ok=False 即该类 FAIL。"""
    pb = strip_comments(read(root, REL["pktbase"]))
    cr = strip_comments(read(root, REL["crafter"]))
    le = strip_comments(read(root, REL["lectern"]))
    sb = strip_comments(read(root, REL["structblk"]))
    st = strip_comments(read(root, REL["settings"]))
    rq = strip_comments(read(root, REL["reqcpp"]))
    ba = strip_comments(read(root, REL["blockact"]))
    neo = strip_comments(read(root, REL["neolib"]))
    py = strip_comments(read(root, REL["pyneolib"]))

    res = {}

    # ---- A：编号权威（宏表 + JSON 镜像 + 旧宏已删）----
    a_n = 0
    a_ok = True
    for pat in (r"#define\s+IDPlayerToggleCrafterSlotRequest\s+306\b",
                r"#define\s+IDSetPlayerInventoryOptions\s+307\b"):
        hit = re.search(pat, pb) is not None
        a_n += 1 if hit else 0
        a_ok = a_ok and hit
    for pat in (r"#define\s+IDContainerSetSlot\b", r"#define\s+IDSkillActivation\b"):
        if re.search(pat, pb):
            a_ok = False           # 旧宏还在 = 编号未收口
    # JSON 镜像表在字符串字面量里（`\"Key\":306`），先把转义反斜杠去掉再匹配
    mirror = neo.replace('\\"', '"')
    hit = re.search(r'"PlayerToggleCrafterSlotRequest"\s*:\s*306\b', mirror) is not None
    a_n += 1 if hit else 0
    a_ok = a_ok and hit
    res["A 306/307 编号权威且旧宏已删"] = (a_ok, a_n)

    # ---- B：306 包头 varint + 坐标定长 i32 ----
    b_body = func_body(cr, r"PlayerToggleCrafterSlotRequest::Serializ\s*\(")
    b_n = 0
    b_ok = False
    if b_body:
        # 包头实参有两个合法形态：内联宏名，或统一走虚函数 `ID()`
        # （本包的实际写法是 `bw.WriteVarUInt32(ID());` —— 原判据只认宏名 ⇒ 假 FAIL）。
        name_re = r"(?:IDPlayerToggleCrafterSlotRequest\b|ID\s*\(\s*\))"
        good = re.search(r"WriteVarUInt32\s*\(\s*" + name_re, b_body)
        bad = re.search(r"WriteUInt8\s*\(\s*" + name_re, b_body)
        ints = len(re.findall(r"WriteInt32\s*\(\s*Pos[XYZ]\s*\)", b_body))
        varpos = re.search(r"WriteBlockPos\s*\(", b_body)
        b_n = (1 if good else 0) + ints + (1 if varpos else 0)
        b_ok = bool(good) and not bad and ints == 3 and not varpos
    res["B 306 包头 varint + 坐标 3×WriteInt32"] = (b_ok, b_n)

    # ---- C：125 字段次序 page -> page_count -> position ----
    c_body = func_body(le, r"LecternUpdate::Serializ\s*\(")
    c_n, c_ok = 0, False
    if c_body:
        i_page = c_body.find("WriteUInt8(Page)")
        i_cnt = c_body.find("WriteUInt8(PageCount)")
        i_pos = c_body.find("WriteBlockPos")
        c_n = sum(1 for x in (i_page, i_cnt, i_pos) if x >= 0)
        c_ok = (i_page >= 0 and i_cnt >= 0 and i_pos >= 0
                and i_page < i_cnt < i_pos)
    res["C 125 次序 page->page_count->position"] = (c_ok, c_n)

    # ---- D：90 有 filtered_structure_name 且在 structure_name 之后 + 共享 settings ----
    d_body = func_body(sb, r"StructureBlockUpdate::Serializ\s*\(")
    d_n, d_ok = 0, False
    if d_body:
        i_name = d_body.find("WriteStringUTF(StructureName)")
        i_filt = d_body.find("WriteStringUTF(FilteredStructureName)")
        i_set = d_body.find("WriteStructureSettings")
        d_n = sum(1 for x in (i_name, i_filt, i_set) if x >= 0)
        d_ok = (i_name >= 0 and i_filt >= 0 and i_set >= 0 and i_name < i_filt)
    res["D 90 filtered_structure_name + 共享 settings"] = (d_ok, d_n)

    # ---- E：StructureSettings 单点化（定义处 + 132 也调用）----
    e_def = re.search(r"inline\s+void\s+WriteStructureSettings\s*\(", st) is not None
    e_zig = re.search(r"WriteVarInt64\s*\(\s*s\.LastEditingPlayerUniqueID\s*\)", st) is not None
    e_use = re.search(r"WriteStructureSettings\s*\(\s*bw\s*,", rq) is not None
    e_n = (1 if e_def else 0) + (1 if e_zig else 0) + (1 if e_use else 0)
    res["E StructureSettings 单点化（132 与 90 共用）"] = (e_def and e_zig and e_use, e_n)

    # ---- F：56 的 NBT 根名必须为空串 ----
    f_body = func_body(ba, r"BlockActorData::TrySerialize\s*\(")
    f_n, f_ok = 0, False
    if f_body:
        good = re.search(r"nbt::Write\s*\(\s*NBT\s*,\s*std::string\s*\{\s*\}\s*,", f_body)
        f_n = 1 if good else 0
        f_ok = bool(good)
        # 反向：出现了非空的根名字面量 ⇒ 直接判错
        if re.search(r"nbt::Write\s*\(\s*NBT\s*,\s*std::string\s*\(\s*\"[^\"]", f_body):
            f_ok = False
    res["F 56 NBT 根名为空串"] = (f_ok, f_n)

    # ---- G：六个根 shim ----
    g_hits = 0
    for shim_rel, target in SHIMS:
        sp = os.path.join(root, shim_rel.replace("/", os.sep))
        try:
            with io.open(sp, encoding="utf-8-sig", errors="replace") as f:
                body = f.read()
        except (IOError, OSError):
            continue
        if "#pragma once" in body and ('#include "%s"' % target) in body:
            g_hits += 1
    res["G 六个根 shim 存在且指向真身"] = (g_hits == len(SHIMS), g_hits)

    # ---- H：7 个 C API 定义齐全 + 编排分派 ----
    h_n, h_ok = 0, True
    for api in C_APIS:
        body = func_body(neo, r"char\s*\*\s*%s\s*\(" % re.escape(api))
        h_n += 1 if body else 0
        h_ok = h_ok and bool(body)
    place = func_body(neo, r"char\s*\*\s*NeoPlaceNbtBlock\s*\(")
    disp = 0
    if place:
        for token in ("CommandBlockUpdate", "NeoUpdateStructureBlock",
                      "NeoWriteBlockActorNbt", "PlayerToggleCrafterSlotRequest"):
            if token in place:
                disp += 1
    h_n += disp
    h_ok = h_ok and disp == 4
    # 回读校验必须真的在编排里（M47 复用）
    h_rb = bool(place) and "StructureRequestManager::Request" in place
    h_n += 1 if h_rb else 0
    h_ok = h_ok and h_rb
    res["H 7 个 C API 定义 + 78/90/56/306 分派 + 回读"] = (h_ok, h_n)

    # ---- I：Python 绑定 ×7（函数定义 + 方法表条目）----
    i_n, i_ok = 0, True
    for cfunc, pyname in PY_BINDINGS:
        has_def = func_body(py, r"PyObject\s*\*\s*%s\s*\(" % re.escape(cfunc)) is not None
        has_tbl = re.search(r'\{\s*"%s"\s*,\s*\(PyCFunction\)\s*%s\s*,'
                            % (re.escape(pyname), re.escape(cfunc)), py) is not None
        i_n += (1 if has_def else 0) + (1 if has_tbl else 0)
        i_ok = i_ok and has_def and has_tbl
    res["I Python 绑定 7 个（定义 + 方法表）"] = (i_ok, i_n)

    return res


# ---------------------------------------------------------------- 自检

GOOD = {
    "application/Packets/PacketBase.h": """
#pragma once
#define IDBlockActorData 56
#define IDStructureBlockUpdate 90
#define IDLecternUpdate 125
#define IDPlayerToggleCrafterSlotRequest 306
#define IDSetPlayerInventoryOptions 307
""",
    "application/Packets/PlayerToggleCrafterSlotRequest.cpp": """
#include "PlayerToggleCrafterSlotRequest.h"
std::vector<unsigned char> PlayerToggleCrafterSlotRequest::Serializ() {
    BinaryWriter bw(24);
    bw.WriteVarUInt32(IDPlayerToggleCrafterSlotRequest);
    bw.WriteInt32(PosX);
    bw.WriteInt32(PosY);
    bw.WriteInt32(PosZ);
    bw.WriteUInt8(Slot);
    bw.WriteBool(Disabled);
    return bw.vect();
}
""",
    "application/Packets/LecternUpdate.cpp": """
#include "LecternUpdate.h"
std::vector<unsigned char> LecternUpdate::Serializ() {
    BinaryWriter bw(32);
    bw.WriteVarUInt32(IDLecternUpdate);
    bw.WriteUInt8(Page);
    bw.WriteUInt8(PageCount);
    pkt_io::WriteBlockPos(bw, Position);
    return bw.vect();
}
""",
    "application/Packets/StructureBlockUpdate.cpp": """
#include "StructureBlockUpdate.h"
std::vector<unsigned char> StructureBlockUpdate::Serializ() {
    BinaryWriter bw(256);
    bw.WriteVarUInt32(IDStructureBlockUpdate);
    bw.WriteUBlockPos(Vec3d{Position.x, Position.y, Position.z});
    bw.WriteStringUTF(StructureName);
    bw.WriteStringUTF(FilteredStructureName);
    bw.WriteStringUTF(DataField);
    bw.WriteBool(IncludePlayers);
    bw.WriteBool(ShowBoundingBox);
    bw.WriteVarInt32(StructureBlockType);
    WriteStructureSettings(bw, Settings);
    bw.WriteVarInt32(RedstoneSaveMode);
    bw.WriteBool(ShouldTrigger);
    bw.WriteBool(Waterlogged);
    return bw.vect();
}
""",
    "application/Packets/StructureSettings.h": """
#pragma once
struct StructureSettings { int64_t LastEditingPlayerUniqueID = 0; };
inline void WriteStructureSettings(BinaryWriter& bw, const StructureSettings& s) {
    bw.WriteVarInt64(s.LastEditingPlayerUniqueID);
}
""",
    "application/Packets/StructureTemplateDataRequest.cpp": """
#include "StructureTemplateDataRequest.h"
std::vector<unsigned char> StructureTemplateDataRequest::Serializ() {
    BinaryWriter bw(192);
    bw.WriteVarUInt32(IDStructureTemplateDataRequest);
    bw.WriteStringUTF(StructureName);
    StructureSettings s;
    WriteStructureSettings(bw, s);
    return bw.vect();
}
""",
    "application/Packets/BlockActorData.cpp": """
#include "BlockActorData.h"
bool BlockActorData::TrySerialize(std::vector<unsigned char>& out, std::string& error) {
    nbt::WriteResult wr = nbt::Write(NBT, std::string{}, nbt::Encoding::NetworkLittleEndian);
    if (!wr) { error = "nbt encode failed"; return false; }
    BinaryWriter bw(64);
    bw.WriteVarUInt32(IDBlockActorData);
    pkt_io::WriteBlockPos(bw, Position);
    bw.Write(wr.data.data(), wr.data.size());
    out = bw.vect();
    return true;
}
""",
    "application/Core/NeoLib.cpp": """
#include "NeoLib.h"
static const char* kTable =
    "\\"AgentAnimation\\":304,\\"PlayerToggleCrafterSlotRequest\\":306,"
    "\\"SetPlayerInventoryOptions\\":307,\\"ServerboundLoadingScreen\\":312";
char* NeoWriteBlockActorNbt(int64_t x, int64_t y, int64_t z,
                            const char* block_name, const char* nbt_json) {
    BlockActorData pkt;
    return r;
}
char* NeoUpdateStructureBlock(int64_t x, int64_t y, int64_t z, const char* nbt_json) {
    StructureBlockUpdate pkt;
    return r;
}
char* NeoUpdateLectern(int64_t x, int64_t y, int64_t z, int32_t page, int32_t page_count) {
    LecternUpdate pkt;
    return r;
}
char* NeoToggleCrafterSlot(int64_t x, int64_t y, int64_t z, int32_t slot, int32_t disabled) {
    PlayerToggleCrafterSlotRequest pkt;
    return r;
}
char* NeoWriteContainerItems(int64_t x, int64_t y, int64_t z, const char* items_json) {
    return r;
}
char* NeoBlockNbtSchema(const char* block_name) { return r; }
char* NeoPlaceNbtBlock(int64_t x, int64_t y, int64_t z,
                       const char* block_name, const char* block_states,
                       const char* nbt_json, int32_t verify, int32_t timeout_ms) {
    CommandBlockUpdate upd;
    char* sub = NeoUpdateStructureBlock(x, y, z, nbt_json);
    char* sub2 = NeoWriteBlockActorNbt(x, y, z, name.c_str(), nbt_json);
    PlayerToggleCrafterSlotRequest pkt;
    StructureRequestManager::Request(conn.get(), nm, pos, size, uid, decoded, err, timeout_ms);
    return r;
}
""",
    "application/Python/py_neolib.cpp": """
#include "Python.h"
static PyObject* py_block_nbt_schema(PyObject* self, PyObject* args) { return 0; }
static PyObject* py_write_block_actor_nbt(PyObject* self, PyObject* args) { return 0; }
static PyObject* py_update_structure_block(PyObject* self, PyObject* args) { return 0; }
static PyObject* py_update_lectern(PyObject* self, PyObject* args) { return 0; }
static PyObject* py_toggle_crafter_slot(PyObject* self, PyObject* args) { return 0; }
static PyObject* py_write_container_items(PyObject* self, PyObject* args) { return 0; }
static PyObject* py_place_nbt_block(PyObject* self, PyObject* args) { return 0; }
static PyMethodDef NeoLibMethods[] = {
    {"block_nbt_schema",       (PyCFunction)py_block_nbt_schema,       METH_VARARGS, ""},
    {"write_block_actor_nbt",  (PyCFunction)py_write_block_actor_nbt,  METH_VARARGS, ""},
    {"update_structure_block", (PyCFunction)py_update_structure_block, METH_VARARGS, ""},
    {"update_lectern",         (PyCFunction)py_update_lectern,         METH_VARARGS, ""},
    {"toggle_crafter_slot",    (PyCFunction)py_toggle_crafter_slot,    METH_VARARGS, ""},
    {"write_container_items",  (PyCFunction)py_write_container_items,  METH_VARARGS, ""},
    {"place_nbt_block",        (PyCFunction)py_place_nbt_block,        METH_VARARGS, ""},
    {NULL, NULL, 0, NULL}
};
""",
    "application/BlockActorData.h":               '#pragma once\n#include "Packets/BlockActorData.h"\n',
    "application/BlockNbtBuilder.h":              '#pragma once\n#include "Packets/BlockNbtBuilder.h"\n',
    "application/LecternUpdate.h":                '#pragma once\n#include "Packets/LecternUpdate.h"\n',
    "application/PlayerToggleCrafterSlotRequest.h":
        '#pragma once\n#include "Packets/PlayerToggleCrafterSlotRequest.h"\n',
    "application/StructureBlockUpdate.h":         '#pragma once\n#include "Packets/StructureBlockUpdate.h"\n',
    "application/StructureSettings.h":            '#pragma once\n#include "Packets/StructureSettings.h"\n',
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
    d = tempfile.mkdtemp(prefix="blocknbt_audit_")
    try:
        # ① 正确版：9 类全过
        write_tree(d, GOOD)
        res = analyze(d)
        bad = [k for k, (ok, _n) in res.items() if not ok]
        checks.append(("正确版 9 类全过", not bad, ",".join(bad)))

        # 以下每个缺陷都必须**恰好**挂掉指定的那一类
        def mutate(name, rel, old, new, expect_key):
            files = copy.deepcopy(GOOD)
            assert files[rel].count(old) == 1, "注入锚点不唯一: %s" % rel
            files[rel] = files[rel].replace(old, new)
            dd = tempfile.mkdtemp(prefix="blocknbt_mut_")
            try:
                write_tree(dd, files)
                r = analyze(dd)
                failed = sorted(k for k, (ok, _n) in r.items() if not ok)
                checks.append(("%s -> 恰好挂 [%s]" % (name, expect_key),
                               failed == [expect_key], "实际挂: %s" % (failed or "无")))
            finally:
                shutil.rmtree(dd, ignore_errors=True)

        mutate("① 306 宏被删回旧名", "application/Packets/PacketBase.h",
               "#define IDPlayerToggleCrafterSlotRequest 306\n#define IDSetPlayerInventoryOptions 307\n",
               "#define IDContainerSetSlot 306\n#define IDSkillActivation 307\n",
               "A 306/307 编号权威且旧宏已删")

        mutate("② 306 包头退回 WriteUInt8", "application/Packets/PlayerToggleCrafterSlotRequest.cpp",
               "    bw.WriteVarUInt32(IDPlayerToggleCrafterSlotRequest);",
               "    bw.WriteUInt8(IDPlayerToggleCrafterSlotRequest);",
               "B 306 包头 varint + 坐标 3×WriteInt32")

        # 实车上包头的实参是虚函数 `ID()` 而不是宏名；判据必须认得这个合法形态，
        # 否则 B 类会在**正当实现**上假 FAIL（本轮实证）。
        files = copy.deepcopy(GOOD)
        files["application/Packets/PlayerToggleCrafterSlotRequest.cpp"] = files[
            "application/Packets/PlayerToggleCrafterSlotRequest.cpp"].replace(
                "    bw.WriteVarUInt32(IDPlayerToggleCrafterSlotRequest);",
                "    bw.WriteVarUInt32(ID());")
        dd = tempfile.mkdtemp(prefix="blocknbt_idform_")
        try:
            write_tree(dd, files)
            r = analyze(dd)
            failed = sorted(k for k, (ok, _n) in r.items() if not ok)
            checks.append(("②b 包头走 ID() 形态（不得假 FAIL）", not failed,
                           "实际挂: %s" % (failed or "无")))
        finally:
            shutil.rmtree(dd, ignore_errors=True)

        mutate("③ 306 坐标改用 varint", "application/Packets/PlayerToggleCrafterSlotRequest.cpp",
               "    bw.WriteInt32(PosX);\n    bw.WriteInt32(PosY);\n    bw.WriteInt32(PosZ);",
               "    pkt_io::WriteBlockPos(bw, pos);",
               "B 306 包头 varint + 坐标 3×WriteInt32")

        mutate("④ 125 字段次序对调", "application/Packets/LecternUpdate.cpp",
               "    bw.WriteUInt8(Page);\n    bw.WriteUInt8(PageCount);",
               "    bw.WriteUInt8(PageCount);\n    bw.WriteUInt8(Page);",
               "C 125 次序 page->page_count->position")

        mutate("⑤ 90 漏写 filtered_structure_name", "application/Packets/StructureBlockUpdate.cpp",
               "    bw.WriteStringUTF(FilteredStructureName);\n",
               "",
               "D 90 filtered_structure_name + 共享 settings")

        mutate("⑥ 132 不再用共享 settings", "application/Packets/StructureTemplateDataRequest.cpp",
               "    WriteStructureSettings(bw, s);\n", "",
               "E StructureSettings 单点化（132 与 90 共用）")

        mutate("⑦ 56 根名写成非空", "application/Packets/BlockActorData.cpp",
               "nbt::Write(NBT, std::string{}, nbt::Encoding::NetworkLittleEndian)",
               'nbt::Write(NBT, std::string("CommandBlock"), nbt::Encoding::NetworkLittleEndian)',
               "F 56 NBT 根名为空串")

        # ⑧ 删根 shim
        files = copy.deepcopy(GOOD)
        del files["application/StructureSettings.h"]
        dd = tempfile.mkdtemp(prefix="blocknbt_shim_")
        try:
            write_tree(dd, files)
            r = analyze(dd)
            failed = sorted(k for k, (ok, _n) in r.items() if not ok)
            checks.append(("⑧ 删 StructureSettings 根 shim -> 恰好挂 G",
                           failed == ["G 六个根 shim 存在且指向真身"],
                           "实际挂: %s" % (failed or "无")))
        finally:
            shutil.rmtree(dd, ignore_errors=True)

        mutate("⑨ C API 改名（未接线）", "application/Core/NeoLib.cpp",
               "char* NeoBlockNbtSchema(const char* block_name)",
               "char* NeoBlockNbtSchemaX(const char* block_name)",
               "H 7 个 C API 定义 + 78/90/56/306 分派 + 回读")

        mutate("⑩ Python 绑定方法表条目丢失", "application/Python/py_neolib.cpp",
               '    {"toggle_crafter_slot",    (PyCFunction)py_toggle_crafter_slot,    METH_VARARGS, ""},\n',
               '    {"toggle_crafter_slotX",   (PyCFunction)py_toggle_crafter_slot,    METH_VARARGS, ""},\n',
               "I Python 绑定 7 个（定义 + 方法表）")

        # ⑪ 注释里写「已接线」——必须**不算**实现（第 68 轮事故形态）
        files = copy.deepcopy(GOOD)
        files["application/Packets/LecternUpdate.cpp"] = files[
            "application/Packets/LecternUpdate.cpp"].replace(
                "    bw.WriteUInt8(Page);\n    bw.WriteUInt8(PageCount);\n"
                "    pkt_io::WriteBlockPos(bw, Position);\n",
                "    // bw.WriteUInt8(Page); bw.WriteUInt8(PageCount);\n"
                "    // pkt_io::WriteBlockPos(bw, Position);\n")
        dd = tempfile.mkdtemp(prefix="blocknbt_cmt_")
        try:
            write_tree(dd, files)
            r = analyze(dd)
            failed = sorted(k for k, (ok, _n) in r.items() if not ok)
            checks.append(("⑪ 字段只在注释里 -> 必须仍判 C 类 FAIL",
                           failed == ["C 125 次序 page->page_count->position"],
                           "实际挂: %s" % (failed or "无")))
        finally:
            shutil.rmtree(dd, ignore_errors=True)

        # ⑫ 地板：空工程必须**不是**全过（防扫描面塌陷造成假绿）
        dd = tempfile.mkdtemp(prefix="blocknbt_empty_")
        try:
            r = analyze(dd)
            failed = [k for k, (ok, _n) in r.items() if not ok]
            checks.append(("⑫ 空工程 9 类全 FAIL（防假绿）", len(failed) == 9,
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
    lines.append("M48（方块 NBT 写入器）接线守门器报告")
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
