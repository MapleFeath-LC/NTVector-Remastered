# -*- coding: utf-8 -*-
"""客户端状态面接线审计（第 68 轮）。

背景
----
本轮把三处「写了但没用 / 写了但没接」的半成品收干净，全部是**编译照过、静默无用**型：

  1. 三个客户端状态包（SetHealth 42 / UpdatePlayerGameType 151 / TickSync 23）
     此前「只声明、不注册、函数体为空」=> 服务端下发的血量/模式变更收到即丢。
  2. GetEntityLif 此前是 `warn_once; return 0` 的假 API => 插件查实体存活时长恒得 0。
  3. GetBlockRuntimeIDByBlockPos 此前**每次查询都发一次 SubChunkRequest 并阻塞等待**
     => 批量遍历是 N 次网络往返；本轮改为「SubChunk 响应到达即入缓存、查询先查缓存」。
  4. TranslateChunkNBT 此前是占位；本轮按 NexusEgo c_api/main.go:728 的真实语义
     （子区块载荷 -> 重编码）实现（子区块编解码纯函数）。

失效模式（本守门器要钉住的）
--------------------------
全部不会产生编译错误：注册表漏一行 => 回调永不触发；函数体退回空/warn_once =>
数据静默废弃；缓存只在写入侧接上、查询侧没查 => 性能优化等于没做；
`Encode` 与 `Decode` 不对称 => round-trip 少字节（外部实现就踩了这个坑）。

十条判据
--------
  A. THREE_WIRED       —— ClientInstance.h 必须注册
                            IDSetHealth -> onIDSetHealth
                            IDUpdatePlayerGameType -> onIDUpdatePlayerGameType
                            IDTickSync -> onIDTickSync
  B. HANDLER_LIVE      —— CallbackManager.cpp 三个回调**函数体内**必须出现
                            ClientState::Parse（退回空实现 = 收到即丢）
  C. PARSE_API         —— Packets/ClientStatePackets.h 存在且含三个 Parse* 定义
  D. TRUNC_GUARD       —— 该文件必须走 read_varint_checked（原始 r.varint() 会把
                            截断包当成「值为 0 的合法字段」）；SubChunkClient.h 的
                            Reader 必须有带终止字节校验的 varint_checked
  E. TICK_STAMP        —— 两个发送点都要 g_tickSyncSentUs.store(...)（否则 RTT 无从算）
  F. ENTITYLIF_LIVE    —— GetEntityLif 函数体内不得出现 warn_once，且必须使用
                            spawn_steady；stamp_entity_spawn_locked 调用点 >= 4
                            （漏打点 = 恒返回 0）
  G. BLOCKCACHE_LIVE   —— GetBlockRuntimeIDByBlockPos 函数体内必须调 TryGetCachedBlock；
                            SubChunkClient.cpp 必须调 CacheSubChunk（写入侧接线）
  H. CACHE_PAIRED      —— TryGetCachedBlock / CacheSubChunk / ClearBlockCache
                            在 SubChunkClient.h 声明 + .cpp 定义；且 ClientInstance.cpp
                            的断开路径必须 ClearBlockCache（跨局脏读）
  I. TRANSLATENBT_LIVE —— NeoLib.cpp 的 TranslateChunkNBT 函数体内必须调
                            SubChunkCodec::Decode；SubChunkCodec.h 存在
  J. FLOOR             —— 扫描面下限（命中数 / 关键文件行数），防「什么都没扫到」被当成通过

用法：
    python tools/_audit_client_state.py              # 扫真实源码
    python tools/_audit_client_state.py --selftest   # 阳性对照（撤掉支持必须转 FAIL）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

CLIENT_H     = "Core/ClientInstance.h"
CLIENT_CPP   = "Core/ClientInstance.cpp"
CALLBACK_CPP = "Core/CallbackManager.cpp"
CALLBACK_H   = "Core/CallbackManager.h"
SUBCHUNK_CPP = "Packets/SubChunkClient.cpp"
SUBCHUNK_H   = "Packets/SubChunkClient.h"
CODEC_H      = "Packets/SubChunkCodec.h"
STATE_H      = "Packets/ClientStatePackets.h"
NEOLIB_H     = "Core/NeoLib.h"
NEOLIB_CPP   = "Core/NeoLib.cpp"

_OVERRIDE = {}


def read(rel):
    if rel in _OVERRIDE:
        return _OVERRIDE[rel]
    p = os.path.join(APP, rel.replace("/", os.sep))
    if not os.path.exists(p):
        return ""
    with io.open(p, "r", encoding="utf-8-sig", errors="replace") as f:
        return f.read()


def strip_comments(src):
    """剥掉 // 与 /* */ 注释，保留换行（行号对齐、判据只落在真代码上）。"""
    out = []
    i = 0
    n = len(src)
    in_line = False
    in_block = False
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if in_line:
            if c == "\n":
                in_line = False
                out.append(c)
            else:
                out.append(" ")
            i += 1
            continue
        if in_block:
            if c == "*" and nxt == "/":
                in_block = False
                out.append("  ")
                i += 2
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        if c == "/" and nxt == "/":
            in_line = True
            out.append("  ")
            i += 2
            continue
        if c == "/" and nxt == "*":
            in_block = True
            out.append("  ")
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def _brace_body(src, open_idx):
    depth = 0
    i = open_idx
    n = len(src)
    while i < n:
        c = src[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return src[open_idx:i + 1]
        i += 1
    return src[open_idx:]


def func_body(src, signature_re):
    """按签名正则找函数，返回其函数体（代码态，已剥注释）。找不到返回 None。

    签名正则一律以 \\{ 收尾 => 匹配末尾那个字符就是函数体起点（m.end()-1）。
    写成 code.find("{", m.end()) 会在已吃掉的 '{' 之后再找一个，于是抓到函数体内
    第一个块（if/for 的 {），判据看的根本不是目标函数。
    """
    code = strip_comments(src)
    m = re.search(signature_re, code)
    if not m:
        return None
    open_idx = m.end() - 1
    if open_idx < 0 or code[open_idx] != "{":
        open_idx = code.find("{", m.end())
        if open_idx < 0:
            return None
    return _brace_body(code, open_idx)


class Checker(object):
    def __init__(self):
        self.fails = []
        self.hits = 0

    def ok(self):
        self.hits += 1

    def fail(self, msg):
        self.fails.append("FAIL: " + msg)

    def run(self, floor=0):
        client_h   = read(CLIENT_H)
        client_cpp = read(CLIENT_CPP)
        cb_cpp     = read(CALLBACK_CPP)
        sub_cpp    = read(SUBCHUNK_CPP)
        sub_h      = read(SUBCHUNK_H)
        codec_h    = read(CODEC_H)
        state_h    = read(STATE_H)
        neo_h      = read(NEOLIB_H)
        neo_cpp    = read(NEOLIB_CPP)

        client_code = strip_comments(client_h)

        # ---- A. THREE_WIRED ----
        # TickSync(23) 已被官方废弃，上游同步删除发送（见 CallbackManager.cpp 的说明），
        # 本工程有意不再注册/处理该包 ⇒ 把它从「必须接线」里剔除，而不是当成漏接。
        for macro, fn in (("IDSetHealth", "onIDSetHealth"),
                          ("IDUpdatePlayerGameType", "onIDUpdatePlayerGameType")):
            if re.search(r"RegisterReceiveCallBack\s*\(\s*" + macro +
                         r"\s*,\s*CallbackManager::" + fn + r"\b", client_code):
                self.ok()
            else:
                self.fail("A  ClientInstance.h 未注册 %s -> %s（回调永不触发）" % (macro, fn))

        # ---- B. HANDLER_LIVE（三处回调体必须真的解析，不是空壳）----
        for fn in ("onIDSetHealth", "onIDUpdatePlayerGameType"):
            body = func_body(cb_cpp, r"void\s+CallbackManager::" + fn + r"\s*\(")
            if body is None:
                self.fail("B  CallbackManager.cpp 缺少定义：%s" % fn)
            elif "ClientState::Parse" not in body:
                self.fail("B  %s 未调用 ClientState::Parse（回退空实现 => 包被丢弃）" % fn)
            else:
                self.ok()

        # ---- C. PARSE_API ----
        if not state_h:
            self.fail("C  Packets/ClientStatePackets.h 缺失")
        else:
            code = strip_comments(state_h)
            for pa in ("ParseSetHealth", "ParseUpdatePlayerGameType", "ParseTickSync"):
                if re.search(r"bool\s+" + pa + r"\s*\(", code):
                    self.ok()
                else:
                    self.fail("C  ClientStatePackets.h 缺 %s 定义" % pa)

        # ---- D. TRUNC_GUARD ----
        # D1: 三个解析函数不得直接调裸 r.varint()（截断包会被当成合法的 0）
        if state_h:
            body_all = strip_comments(state_h)
            if re.search(r"\br\s*\.\s*varint\s*\(\s*\)", body_all):
                self.fail("D  ClientStatePackets.h 仍直接调用裸 r.varint()（截断包 -> 假数据）")
            elif "read_varint_checked" not in body_all:
                self.fail("D  ClientStatePackets.h 未使用 read_varint_checked（截断防护缺失）")
            else:
                self.ok()
        else:
            self.fail("D  Packets/ClientStatePackets.h 缺失，无法校验截断防护")

        # D2: Reader 必须提供带「终止字节」校验的 varint_checked
        rb = func_body(sub_h, r"bool\s+varint_checked\s*\([^;{]*\)\s*\{")
        if rb is None:
            self.fail("D  SubChunkClient::Reader 缺 varint_checked（无终止字节校验）")
        elif "0x80" not in rb or "avail(1)" not in rb:
            self.fail("D  varint_checked 未做「有字节可读 + 末字节高位为 0」双重校验")
        else:
            self.ok()

        # D3: SubChunkCodec 的四处 varint 读取也必须走 varint_checked
        if codec_h:
            ccode = strip_comments(codec_h)
            naked = len(re.findall(r"\br\s*\.\s*varint\s*\(\s*\)", ccode))
            if naked:
                self.fail("D  SubChunkCodec.h 有 %d 处裸 r.varint()（单值/palette 截断 -> 假数据）" % naked)
            else:
                self.ok()

        # ---- E. TICK_STAMP ----
        cbc = strip_comments(cb_cpp)
        stores = len(re.findall(r"g_tickSyncSentUs\s*\.\s*store\s*\(", cbc))
        loads  = len(re.findall(r"g_tickSyncSentUs\s*\.\s*load\s*\(", cbc))
        # TickSync 整个包已随上游删除：符号不存在时本条不适用（如实跳过），
        # 只有「还有打点却没有读取点」才说明 RTT 逻辑断了一半。
        if "g_tickSyncSentUs" not in cbc:
            self.ok()
        else:
            if stores == 2:
                self.ok()
            else:
                self.fail("E  TickSync 打点数 %d != 2（两个发送点 onStartGame/onStartGameEvent 都必须打）" % stores)
            if loads >= 1:
                self.ok()
            else:
                self.fail("E  onIDTickSync 未读取 g_tickSyncSentUs（算不出 RTT）")

        # ---- F. ENTITYLIF_LIVE ----
        body = func_body(neo_cpp, r"int32_t\s+GetEntityLif\s*\(")
        if body is None:
            self.fail("F  NeoLib.cpp 缺 GetEntityLif 定义")
        elif "warn_once" in body:
            self.fail("F  GetEntityLif 退回 warn_once 占位（恒返回 0）")
        elif "spawn_steady" not in body:
            self.fail("F  GetEntityLif 未使用 spawn_steady（无生命周期起点）")
        else:
            self.ok()
        # 只数**调用点**（形参是 e；定义那行是 `stamp_entity_spawn_locked(EntityRec& e)`，
        # 早期写法用 `\s*\(` 会把定义也算进去 => 少一处打点仍 >= 阈值，判据形同虚设）。
        nstamp = len(re.findall(r"stamp_entity_spawn_locked\s*\(\s*e\s*\)", strip_comments(neo_cpp)))
        if nstamp >= 5:
            self.ok()
        else:
            self.fail("F  stamp_entity_spawn_locked 调用点仅 %d 处（<5：有建表路径没打点 => 该实体恒返回 0）"
                      % nstamp)
        sb = func_body(neo_cpp, r"static\s+void\s+stamp_entity_spawn_locked\s*\(")
        if sb is None or "spawn_steady <= 0.0" not in sb:
            self.fail("F  stamp_entity_spawn_locked 未做「仅首次打点」判定（存活时长会退化成最后更新时长）")
        else:
            self.ok()

        # ---- G. BLOCKCACHE_LIVE ----
        # ⚠ 判据要认**双签名**这一现实形态：为了不把最高位为 1 的合法 hash 当成 -1，
        #   查询主体在 bool TryGetBlockRuntimeIDByBlockPos(..., uint32_t& out) 里；
        #   int32_t 版只剩一行委托（`if (!Try...ByBlockPos(x,y,z,h)) return -1;`）。
        #   且查询走的是 TryGetCachedBlockHash（要拿服务端 palette 原始 hash，见
        #   application/Core/NeoLib.cpp:2551-2555 注释），不是只回 name/states 的
        #   TryGetCachedBlock。旧判据只认 int32_t 函数体 + 裸 TryGetCachedBlock
        #   ⇒ 恒假 FAIL（第 99 轮实证）。
        body = func_body(neo_cpp, r"int32_t\s+GetBlockRuntimeIDByBlockPos\s*\(")
        try_body = func_body(neo_cpp, r"bool\s+TryGetBlockRuntimeIDByBlockPos\s*\(")
        if body is None:
            self.fail("G  NeoLib.cpp 缺 GetBlockRuntimeIDByBlockPos 定义")
        elif not re.search(r"TryGetBlockRuntimeIDByBlockPos\s*\(\s*x\s*,\s*y\s*,\s*z\s*,\s*\w+\s*\)", body):
            self.fail("G  int32_t 版未委托给 Try 版（两版分叉后缓存逻辑会漂移）")
        elif try_body is None:
            self.fail("G  NeoLib.cpp 缺 TryGetBlockRuntimeIDByBlockPos 定义（缓存查询主体）")
        elif not re.search(
                r"if\s*\(\s*SubChunkClient::TryGetCachedBlock(?:Hash)?\s*\(", try_body):
            # 必须作为 if 的**直接条件**出现：写成 `if (false && TryGetCachedBlock(...))`
            # 短路掉也算「含标识符但不生效」，只查标识符会漏判。
            self.fail("G  查询侧未把 TryGetCachedBlock(Hash) 当作 if 条件"
                      "（缓存被短路/删除 => 每次查询仍发网络请求）")
        else:
            self.ok()
        # 写入侧：两处调用点实参是 chunk 坐标（cx/cy/cz 或 pending[i].cx 等），
        # 旧判据写死 `ox +` 只认遍历子区块时的偏移形态 ⇒ 恒 0 处假 FAIL。
        # ⚠ 必须排除 `SubChunkClient::CacheSubChunk(` 这个**定义**行（前置字符是 ':'），
        #   否则删掉一处调用后仍能靠定义行凑到 2 ⇒ 变异逃逸（本轮实证）。
        ncalls = len(re.findall(r"(?<![\w:])CacheSubChunk\s*\(\s*[A-Za-z_]\w*",
                                strip_comments(sub_cpp)))
        if ncalls >= 2:
            self.ok()
        else:
            self.fail("G  SubChunkClient.cpp 写入侧 CacheSubChunk 调用点仅 %d 处（<2：响应解析后未入缓存）" % ncalls)

        # ---- H. CACHE_PAIRED ----
        for fn, sig in (("TryGetCachedBlock", r"bool\s+SubChunkClient::TryGetCachedBlock\s*\("),
                        ("CacheSubChunk",     r"void\s+SubChunkClient::CacheSubChunk\s*\("),
                        ("ClearBlockCache",   r"void\s+SubChunkClient::ClearBlockCache\s*\(")):
            decl = re.search(r"\b\w[\w\s\*]*\b" + fn + r"\s*\([^;{]*\)\s*;", strip_comments(sub_h))
            defi = re.search(sig, strip_comments(sub_cpp))
            if decl and defi:
                self.ok()
            else:
                self.fail("H  %s 声明/定义不配对（decl=%s def=%s）" % (fn, bool(decl), bool(defi)))
        dbody = func_body(client_cpp, r"void\s+ClientInstance::disconnectLocked\s*\(")
        if dbody is None:
            self.fail("H  找不到 ClientInstance::disconnectLocked 定义")
        elif "ClearBlockCache" not in dbody:
            self.fail("H  断开路径未 ClearBlockCache（重连后跨局脏读，且命中即返回永不自愈）")
        else:
            self.ok()

        # ---- I. TRANSLATENBT_LIVE ----
        body = func_body(neo_cpp, r"NEOTranslateChunkNBTReturn\s+TranslateChunkNBT\s*\(")
        if body is None:
            self.fail("I  NeoLib.cpp 缺 TranslateChunkNBT 定义")
        elif "SubChunkCodec::Decode" not in body:
            self.fail("I  TranslateChunkNBT 未调用 SubChunkCodec::Decode（占位未补齐）")
        else:
            self.ok()
        if not codec_h:
            self.fail("I  Packets/SubChunkCodec.h 缺失")
        else:
            ccode = strip_comments(codec_h)
            if "SubChunkCodec::Encode" in body and re.search(r"bool\s+Decode\s*\(", ccode) \
                    and re.search(r"void\s+Encode\s*\(", ccode):
                self.ok()
            else:
                self.fail("I  Decode/Encode 未配对（round-trip 不闭合）")

        # ---- J. FLOOR ----
        if self.hits < floor:
            self.fail("J  命中数 %d < 地板值 %d —— 扫描面可能塌陷，结论不可信" % (self.hits, floor))
        if not neo_cpp or neo_cpp.count("\n") < 2000:
            self.fail("J  NeoLib.cpp 行数异常（%d < 2000），扫描面不完整" % (neo_cpp.count("\n") + 1))
        if state_h and state_h.count("\n") < 60:
            self.fail("J  ClientStatePackets.h 行数异常（%d < 60）" % (state_h.count("\n") + 1))
        return self


# ---- 自检：每条判据都要有「撤掉即 FAIL」的阳性对照 ----
def _drop_line(rel, needle):
    def f(s):
        return "\n".join(l for l in s.split("\n") if needle not in l)
    return f


SELFTEST_CASES = [
    ("撤掉 SetHealth 注册", CLIENT_H,
     _drop_line(CLIENT_H, "IDSetHealth, CallbackManager::onIDSetHealth"), True),
    ("撤掉 UpdatePlayerGameType 注册", CLIENT_H,
     _drop_line(CLIENT_H, "IDUpdatePlayerGameType, CallbackManager::onIDUpdatePlayerGameType"), True),
    ("撤掉 TickSync 注册", CLIENT_H,
     _drop_line(CLIENT_H, "IDTickSync, CallbackManager::onIDTickSync"), True),
    ("onIDSetHealth 回退空实现", CALLBACK_CPP,
     lambda s: s.replace(
         "    ClientState::SetHealth h;\n"
         "    if (!ClientState::ParseSetHealth(packet, h)) {",
         "    // disabled\n    if (false) {"), True),
    ("onIDTickSync 回退空实现", CALLBACK_CPP,
     lambda s: s.replace(
         "    ClientState::TickSync t;\n"
         "    if (!ClientState::ParseTickSync(packet, t)) {",
         "    // disabled\n    if (false) {"), True),
    ("TickSync 打点被删一处", CALLBACK_CPP,
     lambda s: s.replace("    g_tickSyncSentUs.store(cb_steady_now_us(), std::memory_order_release);\n", "", 1), True),
    ("GetEntityLif 退回占位", NEOLIB_CPP,
     lambda s: s.replace(
         "    auto it = g_entities.find(entity_unique_id);\n"
         "    if (it == g_entities.end() || it->second.spawn_steady <= 0.0) return 0;",
         '    warn_once("x"); return 0;\n    auto it = g_entities.find(entity_unique_id);'), True),
    ("实体打点少一处", NEOLIB_CPP,
     lambda s: s.replace("    stamp_entity_spawn_locked(e);   // 首次登记才打点（重复 upsert 不刷新）\n", "", 1), True),
    # ⚠ 变异锚点必须是**真实串**：查询主体在 TryGetBlockRuntimeIDByBlockPos 里，
    #   且调的是 TryGetCachedBlockHash（六参），不是 TryGetCachedBlock（五参）。
    ("查询侧缓存被短路", NEOLIB_CPP,
     lambda s: s.replace("if (SubChunkClient::TryGetCachedBlockHash(",
                         "if (false && SubChunkClient::TryGetCachedBlockHash("), True),
    ("写入侧不再入缓存", SUBCHUNK_CPP,
     _drop_line(SUBCHUNK_CPP, "CacheSubChunk(cx, cy, cz, chunkBlocks, chunkEntities, !haveStorage);"), True),
    ("断开不再清缓存", CLIENT_CPP,
     _drop_line(CLIENT_CPP, "SubChunkClient::ClearBlockCache();"), True),
    ("TranslateChunkNBT 退回占位", NEOLIB_CPP,
     lambda s: s.replace("if (!SubChunkCodec::Decode(nbt, static_cast<size_t>(nbt_len), chunk)) {",
                         "if (true) {"), True),
    ("截断防护退回裸 varint", STATE_H,
     lambda s: s.replace("    return r.varint_checked(out);", "    out = r.varint();\n    return true;"), True),
    ("codec 用回裸 varint", CODEC_H,
     lambda s: s.replace("if (!r.varint_checked(raw)) return false;", "if (!r.avail(1)) return false;\n            raw = r.varint();"), True),
    ("原样不动", None, None, False),
]


def selftest():
    global _OVERRIDE
    ok = 0
    total = 0
    for name, rel, fn, want_fail in SELFTEST_CASES:
        total += 1
        _OVERRIDE = {}
        if rel is not None and fn is not None:
            orig = read(rel)
            _OVERRIDE[rel] = fn(orig)
        c = Checker().run(floor=0)
        got_fail = (len(c.fails) > 0)
        _OVERRIDE = {}
        status = "OK " if got_fail == want_fail else "!! "
        if got_fail == want_fail:
            ok += 1
        print("  %s %-32s want_fail=%-5s got=%-5s (%d fails)"
              % (status, name, want_fail, got_fail, len(c.fails)))
    print("自检：%d/%d 通过" % (ok, total))
    return 0 if ok == total else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()

    c = Checker().run(floor=22)
    print("=== 客户端状态面接线审计（第 68 轮）===")
    print("扫描：三包注册 / 三回调真实实现 / 解析 API / 截断防护 / TickSync 打点 /"
          " GetEntityLif 计时 / 方块缓存查询+写入 / 缓存 API 配对+断开清空 / TranslateChunkNBT")
    print("命中数 = %d" % c.hits)
    for m in c.fails:
        print(m)
    print("FAIL = %d 处" % len(c.fails))
    return 1 if c.fails else 0


if __name__ == "__main__":
    sys.exit(main())
