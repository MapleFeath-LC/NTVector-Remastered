# -*- coding: utf-8 -*-
"""世界/区块数据面接线审计（第 67 轮 M44/M45，删减版）。

背景
----
第 67 轮曾落地两块能力：M45 区块 blob 握手 + M44 实体元数据。
后经用户决策，这两块（SetActorData / 实体元数据表 / blob 缓存 / ClientCacheMissResponse）
**整体下线**，相关回调、解析器、查询 API、Python 绑定均已删除。

本守门器仅保留**仍然生效**的接线与数据完整性检查：
  A. LEVELCHUNK_WIRED —— LevelChunk(58) 仍在链路上（区块哈希协商的 135 发送侧）。
  C. HANDLER_DEF —— onLevelChunk 回调定义存在。
  F. ENTITY_TABLE —— EntityMetadata.h 键表完整性（136 键 / 126 旗标 / 名表 136 条）。
       该头仍被 AddPlayerTail.h / BinaryWriter.h 引用，表被截断即协议错位。
  I. NBT_SHARED —— NetworkNbtReader.h 仍被 SubChunkClient.cpp 共用，未内联回退。
  J. FLOOR —— 扫描面下限 + EntityMetadata.h 行数下限。

失效模式（本守门器要钉住的）
--------------------------
全部是「编译照过、静默无用」型：注册表漏一行 => 区块数据不下发；键表被截断 => 解析错位；
NBT 解析去重回退 => 两份实现漂移。

用法：
    python tools/_audit_world_entity.py              # 扫真实源码
    python tools/_audit_world_entity.py --selftest   # 阳性对照（撤掉支持必须转 FAIL）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

CLIENT_H     = "Core/ClientInstance.h"
CALLBACK_CPP = "Core/CallbackManager.cpp"
SUBCHUNK_CPP = "Packets/SubChunkClient.cpp"
META_H       = "Packets/EntityMetadata.h"
NBT_H        = "Packets/NetworkNbtReader.h"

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
    """剥掉 // 与 /* */ 注释，保留换行（行号可对齐、判据只落在真代码上）。"""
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


class Checker(object):
    def __init__(self):
        self.fails = []
        self.hits = 0

    def fail(self, msg):
        self.fails.append("FAIL: " + msg)

    def run(self, floor=0):
        client_h = read(CLIENT_H)
        cb_cpp   = read(CALLBACK_CPP)
        sub_cpp  = read(SUBCHUNK_CPP)
        meta_h   = read(META_H)
        nbt_h    = read(NBT_H)

        client_code = strip_comments(client_h)

        # ---- A. LEVELCHUNK_WIRED ----
        if re.search(r"RegisterReceiveCallBack\s*\(\s*IDLevelChunk\s*,\s*CallbackManager::onLevelChunk\b", client_code):
            self.hits += 1
        else:
            self.fail("A  ClientInstance.h 未注册 IDLevelChunk -> onLevelChunk（区块哈希侧不触发）")

        # ---- C. HANDLER_DEF（onLevelChunk 定义形态）----
        if re.search(r"void\s+CallbackManager::onLevelChunk\s*\(", strip_comments(cb_cpp)):
            self.hits += 1
        else:
            self.fail("C  CallbackManager.cpp 缺少定义：CallbackManager::onLevelChunk")

        # ---- F. ENTITY_TABLE ----
        if not meta_h:
            self.fail("F  Packets/EntityMetadata.h 缺失")
        else:
            mk = re.search(r"kEntityDataKeyCount\s*=\s*(\d+)", strip_comments(meta_h))
            # 旗标计数只能读**枚举项** EntityDataFlagCount，不能读静态常量 kEntityDataFlagCount：
            # 真身的静态常量是转述形态 —— application/Packets/EntityMetadata.h:296
            #   static const uint32_t kEntityDataFlagCount = static_cast<uint32_t>(EntityDataFlagCount);
            # 它右侧是 static_cast 而不是字面量，所以旧正则 kEntityDataFlagCount\s*=\s*(\d+)
            # 在真身上永远匹配不到，把正确的 126 报成「缺」—— 假阳性。
            # 负向断言 (?<!k) 是为了防止正则退回去匹配同一行里的 kEntityDataFlagCount（两者只差一个 k 前缀），
            # 那样在「枚举被改、静态常量没改」的场景下会假通过。
            mf = re.search(r"(?<!k)EntityDataFlagCount\s*=\s*(\d+)", strip_comments(meta_h))
            if not mk or int(mk.group(1)) != 136:
                self.fail("F  kEntityDataKeyCount 不是 136（实为 %s）" % (mk.group(1) if mk else "缺"))
            else:
                self.hits += 1
            if not mf or int(mf.group(1)) != 126:
                # 文案说清读的是枚举项，并对「缺」补一句成因，免得下一个人又以为是键表被截断。
                self.fail("F  EntityDataFlagCount（枚举项）不是 126（实为 %s）"
                          % (mf.group(1) if mf else "缺 —— 枚举里找不到 EntityDataFlagCount = <数字>"))
            else:
                self.hits += 1
            # 名表条目数（防止枚举改了名表没跟）
            name_block = re.search(r"kEntityDataKeyNames\s*\[[^\]]*\]\s*=\s*\{(.*?)\};",
                                   strip_comments(meta_h), re.S)
            if not name_block:
                self.fail("F  kEntityDataKeyNames 数组缺失")
            else:
                cnt = len(re.findall(r'"[^"]*"', name_block.group(1)))
                if cnt != 136:
                    self.fail("F  kEntityDataKeyNames 条目数 %d != 136" % cnt)
                else:
                    self.hits += 1

        # ---- I. NBT_SHARED ----
        if not nbt_h:
            self.fail("I  Packets/NetworkNbtReader.h 缺失（NBT 解析未共享）")
        elif "NetworkNbt::ReadCompound" not in strip_comments(sub_cpp):
            self.fail("I  SubChunkClient.cpp 未使用 NetworkNbt::ReadCompound（去重已回退）")
        else:
            self.hits += 1

        # ---- J. FLOOR ----
        if self.hits < floor:
            self.fail("J  命中数 %d < 地板值 %d —— 扫描面可能塌陷，结论不可信" % (self.hits, floor))
        meta_lines = meta_h.count("\n") + 1
        if meta_lines < 400:
            self.fail("J  EntityMetadata.h 行数 %d < 400 —— 键表疑似被截断" % meta_lines)
        return self


# ---- 自检：每条判据都要有「撤掉即 FAIL」的阳性对照 ----
def _drop_line(rel, needle):
    def f(s):
        lines = s.split("\n")
        return "\n".join(l for l in lines if needle not in l)
    return f


SELFTEST_CASES = [
    ("撤掉 LevelChunk 注册", CLIENT_H,
     _drop_line(CLIENT_H, "IDLevelChunk, CallbackManager::onLevelChunk"), True),
    ("键表计数被改", META_H,
     lambda s: s.replace("kEntityDataKeyCount = 136;", "kEntityDataKeyCount = 135;"), True),
    # 变异锚点必须是源码里的**真实串且唯一命中**：判据 F 现在读的是枚举项，
    # 所以变异也要打在枚举项上。真身 :294 是 `EntityDataFlagCount = 126,`（带逗号）；
    # 带逗号既能把命中钉死在枚举项这一行，也不会波及 :296 的静态常量（那里没有 "= 126,"）。
    ("旗标计数被改", META_H,
     lambda s: s.replace("EntityDataFlagCount = 126,", "EntityDataFlagCount = 125,"), True),
    ("NBT 解析不再共享", SUBCHUNK_CPP,
     lambda s: s.replace("NetworkNbt::ReadCompound", "/*inline*/"), True),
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
        print("  %s %-34s want_fail=%-5s got=%-5s (%d fails)"
              % (status, name, want_fail, got_fail, len(c.fails)))
    print("自检：%d/%d 通过" % (ok, total))
    return 0 if ok == total else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()

    c = Checker().run(floor=6)
    print("=== 世界/区块数据面接线审计（M44/M45 删减版）===")
    print("扫描：LevelChunk 注册 / onLevelChunk 定义 / EntityMetadata 键表 136-126 /"
          " NBT 解析共享")
    print("命中数 = %d" % c.hits)
    for m in c.fails:
        print(m)
    print("FAIL = %d 处" % len(c.fails))
    return 1 if c.fails else 0


if __name__ == "__main__":
    sys.exit(main())
