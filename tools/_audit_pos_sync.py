# -*- coding: utf-8 -*-
"""位置/落地状态同步审计：服务端给出新位置之后，本地两套状态必须同步、并按需回推；
出站 on_ground 不得写死。

为什么需要这个检查器
------------------
本工程有**两条**向服务端报告自己位置的通道，而默认配置下只有一条是活的：

  ① ClientInstance::BaseTick 里的 20 TPS 心跳（runLoopAuthInput）
     —— 但它的调用条件是
            if (TickHandel != nullptr && m_source_auth_input) TickHandel(this);
        而 m_source_auth_input 只有 onStartGame 里 ``Params::AutoAuthInput`` 为真时才置位，
        那个开关只有命令行 ``--auto_auth_input`` 才打开（外部启动器不传）。
     ⇒ 默认配置下**没有任何周期性 PlayerAuthInput**。
  ② 插件按需推送：engine.move() / add_pot_*() / add_head_*() 各自调用
     ClientInstance::updateLocalPlayerStateOnServer()（在 ① 不成立时它才真的发包）。

实服踩过：onIDRespawn 的 state=1 分支只把重生坐标写进本地、注释里却写着"交给 tick 线程"，
于是服务端**从未收到**重生坐标 —— 机器人重生后仍停在死亡位置。
（同源缺陷：MovePlayer{mode=teleport} 送达时同理，光 addInput(37) 把
 InputFlagHandledTeleport 攒在队列里没人发，服务端就会一直忽略我方后续位置上报。）

实服还踩过（第 59 轮）：出站 on_ground 恒写 true，等于每一包都在告诉服务端
"我站在地面上"，服务端因此**不给机器人施加重力** —— 表现是机器人悬空不掉落。
成因是唯一能拿到权威落地状态的两处都被丢掉了：
  * CorrectPlayerMovePrediction 里读出来的 on_ground 被 ``// ignored``
  * MovePlayer 的 on_ground 干脆不解析

本检查器把三段不变量钉死：

  A. PUSH —— 把**服务端给的位置**写进本地玩家的站点，必须在同一函数内调用
     updateLocalPlayerStateOnServer()，除非该函数在白名单里（那种情况下服务端自己
     就是位置的发起方，它不需要我方回推）。函数名白名单同时要求「白名单里的函数真的存在」，
     防止白名单腐烂成一个永不命中的摆设。（只扫 Core/CallbackManager.cpp）

  B. STORE —— 两套状态存储必须同时更新：
        LocalPlayer::position  -> engine.get_pot() / on_local_move_player
        NeoLib 的 g_local      -> neolib.get_player_pos / prism.get_pos_xyz
     只更新一份的后果：两个 API 报出互相矛盾的坐标；更实际的是插件下一次
     add_pot_*/move() 会以陈旧的那份为基准算出错误的新坐标。（只扫 Core/CallbackManager.cpp）

  C. ONGROUND —— 给**要发出去的包**赋 isOnGround / OnGround 的地方，其右值必须经
     ``Params::pos_gravity`` 门控（打开时回填服务端下发的真实落地状态），
     不得写死成常量。例外：包结构体内部的**成员默认值声明**
     （``bool OnGround = true;``）—— 那是线格式默认值，不是发送决策。
     （扫 C_TARGETS 列出的文件）

用法：
    python tools/_audit_pos_sync.py              # 扫真实源码
    python tools/_audit_pos_sync.py --selftest   # 阳性对照（检查器本身是否有效）
退出码：0 = 无问题；1 = 有 FAIL
"""

import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

TARGET = "Core/CallbackManager.cpp"

# 把服务端位置写进**本地玩家**的站点的三种写法
# ⚠ SetPositionDirect 是锁化直写入口（不加锁的 `position =` 已被禁），必须与
#   SetPosition 一并认，否则锁化改造会被误报成「两套存储只更新了一套」。
RE_WRITE = re.compile(
    r"\b(?:localPlayer|lp|local_player)\s*->\s*(?:position\s*=|SetPosition(?:Direct)?\s*\()")
# 另一套存储（NeoLib 原生状态）。
# ⚠ NeoSetLocalPlayerOnMove 是第 60 轮的**合并写入**入口（一次加锁写全 pos/rot/on_ground），
#   其内部含 NeoSetLocalPlayerPos 的 g_local.x/y/z 赋值（NeoLib.cpp 的 OnMove 体与
#   NeoSetLocalPlayerPos 同语义）⇒ 语义上就是「写了 Neo 存储」，必须一并认。
RE_STORE = re.compile(r"\b(?:NeoSetLocalPlayerPos|NeoSetLocalPlayerOnMove)\s*\(")
# 按需推送（= 立刻发一份带当前位置的 PlayerAuthInput）
RE_PUSH = re.compile(r"\bupdateLocalPlayerStateOnServer\s*\(")

# 函数名：回溯最近的 `Ret Class::Func(`；本文件全是 `void CallbackManager::X(...)`
RE_FUNC = re.compile(r"^\s*[\w:<>\*&\s]*?([A-Za-z_]\w*)\s*::\s*([A-Za-z_]\w*)\s*\(")


def _paren_tail(lines, li, open_col, lookahead=2):
    """从 (li, open_col) 处的 '(' 起配平括号，返回右括号之后的文本
    （本行剩余 + 后续最多 lookahead 行的拼接）。用于判「下一 token」。"""
    depth = 0
    i, j = li, open_col
    while i < len(lines):
        line = lines[i]
        while j < len(line):
            c = line[j]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    tail = line[j + 1:]
                    tail += " " + " ".join(lines[i + 1:i + 1 + lookahead])
                    return tail
            j += 1
        i += 1
        j = 0
    return ""


def _is_def_head(lines, li, m):
    """`Class::Func(` 是**定义头**还是**调用语句**？

    ⚠ RE_FUNC 只按行首形态匹配 ⇒ 行首的静态方法**调用语句**
      （`EntityStateStore::StoreWorld(sg);` / `EntityStateStore::Clear();`）
      也会被当成函数头，把宿主函数的 span 拦腰截断 —— 宿主后半段的站点会被
      归到一个不存在的「函数」名下，从而绕过 PUSH_WHITELIST（第 72 轮接线
      StoreWorld 后实测到的假阳性）。
    判据：跳过配对括号后，首个非空白字符是 ';' ⇒ 调用语句；否则视为定义头。
    """
    return _paren_tail(lines, li, m.end() - 1).lstrip()[:1] != ";"

# ---- 不变量 C 的扫描面：所有会给"要发出去的包"赋 on_ground 的文件 ----
C_TARGETS = [
    "Core/CallbackManager.cpp",      # runLoopAuthInput 的 PlayerAuthInput.isOnGround
    # move() / sendHeadRotationPacket() 已拆到独立 TU（engine.cpp 只剩注册表），
    # 出站 MovePlayer.OnGround 的两处门控在 engine_movement.cpp；prism 的
    # send_player_movement 在 py_prism_game.cpp。旧的 engine.cpp 单点已不存在。
    "Python/engine.cpp",
    "Python/engine_movement.cpp",
    "Python/py_prism_game.cpp",
    "Packets/MovePlayer.h",          # 成员默认值（合法）+ 解析（不参与发送决策）
    "Packets/PlayerAuthInput.h",     # 成员默认值（合法）
]
RE_ONGROUND_ASSIGN = re.compile(r"\b(?:isOnGround|OnGround)\s*=\s*([^;]+);")
# 声明（局部变量 / 结构体成员默认值）：`bool OnGround = true;`
#                              `bool isOnGround = false;`
#                              `const bool isOnGround = (flags & FLAG_ON_GROUND) != 0;`
# 这些都**不是**「给要发出去的包赋值」，调用方可自由覆盖，故豁免。
# ⚠ 必须涵盖 const / static / unsigned 等前缀：MoveActorDelta 的解析里就有
#   `const bool isOnGround = (flags & FLAG_ON_GROUND) != 0;`（那是别的实体，不是出站）。
#   漏了前缀会把这一行误报成「出站 on_ground 写死」。
RE_ONGROUND_DECL = re.compile(
    r"^\s*(?:(?:const|static|unsigned|volatile)\s+)*"
    r"(?:bool|char|int|short|long|auto|uint8_t|uint8|uint16_t|uint32_t|size_t)\s+"
    r"(?:isOnGround|OnGround)\s*=")
GATE = "Params::pos_gravity"

# 白名单：服务端自己就是位置的发起方 -> 不需要回推。
# 每条都必须写明理由，且「函数必须真的存在」（否则报 FAIL）。
PUSH_WHITELIST = {
    "onStartGame": "位置来自 start_game，是登录那一刻服务端自己的值；随后由插件按需推送",

    "onChangeDimension": "本包就是服务端宣告「你在新维度的新坐标」，它本来就知道我方在哪",
    "onIDCorrectPlayerMovePrediction": "本包是服务端对我方预测位置的权威校正值，无需回推",
}

# 地板值：扫真实文件时至少要看到这么多命中，否则判定「检查器根本没看进东西」
# （上限随实现增长；这里取当前实测值做地板，只用来发现"检查器空转"）
FLOOR_WRITE = 4
FLOOR_PUSH = 2
# 至少这么多个出站 on_ground 点被门控：CallbackManager 1 处 + engine.cpp 2 处
FLOOR_ONGROUND = 3


def strip_line_comments(src):
    """逐行去掉 // 之后的内容。行号保持不变。

    ⚠ 必须做：承重注释里就写着 ``localPlayer->position = ...`` / ``a.isOnGround = true;``
      这种反例，不去注释会把注释本身报成缺陷（假阳性）。
    """
    out = []
    for line in src.splitlines():
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return out


def function_spans(lines):
    """返回 [(func_name, start_idx, end_idx_exclusive)]，按函数定义头切分。"""
    heads = []
    for i, line in enumerate(lines):
        m = RE_FUNC.match(line)
        if m and _is_def_head(lines, i, m):
            heads.append((i, m.group(2)))
    spans = []
    for k, (i, name) in enumerate(heads):
        end = heads[k + 1][0] if k + 1 < len(heads) else len(lines)
        spans.append((name, i, end))
    return spans


def check_sources(sources, strict_whitelist=True):
    """sources: {相对路径: 源码文本} -> findings: [(level, rel, line_no, msg)]

    strict_whitelist：是否要求白名单里的函数真的存在。真实扫描要（防白名单腐烂）；
    自检片段只含一两个函数，必须关掉（否则每次都会额外报几条"白名单函数不存在"）。
    """
    findings = []
    for rel, src in sorted(sources.items()):
        lines = strip_line_comments(src)
        seen_funcs = set()
        for fn, start, end in function_spans(lines):
            seen_funcs.add(fn)
            writes, stores, pushes = [], [], []
            for i in range(start, end):
                if RE_WRITE.search(lines[i]):
                    writes.append(i)
                if RE_STORE.search(lines[i]):
                    stores.append(i)
                if RE_PUSH.search(lines[i]):
                    pushes.append(i)
            if not (writes or stores):
                continue

            # ---- 不变量 A：PUSH ----
            if writes and not pushes and fn not in PUSH_WHITELIST:
                for i in writes:
                    findings.append(("FAIL", rel, i + 1,
                                     "写了服务端给的位置但**没有**回推：" + fn +
                                     "() 之后没有 updateLocalPlayerStateOnServer()。"
                                     "默认配置下没有周期性 PlayerAuthInput，"
                                     "服务端收不到 => 机器人停在上一次被认可的位置"))
            if writes and fn in PUSH_WHITELIST:
                findings.append(("OK", rel, writes[0] + 1,
                                 "白名单（服务端发起）：" + fn + "() - " + PUSH_WHITELIST[fn]))

            # ---- 不变量 B：STORE（双向） ----
            if writes and not stores:
                for i in writes:
                    findings.append(("FAIL", rel, i + 1,
                                     "两套存储只更新了一套：" + fn + "() 写了 LocalPlayer::position"
                                     " 但没有 NeoSetLocalPlayerPos() => neolib/prism 查询"
                                     "仍返回旧坐标"))
            if stores and not writes:
                for i in stores:
                    findings.append(("FAIL", rel, i + 1,
                                     "两套存储只更新了一套：" + fn + "() 写了 NeoSetLocalPlayerPos()"
                                     " 但没有写 LocalPlayer::position => engine.get_pot()"
                                     " 与 neolib.get_player_pos() 会互相矛盾"))

        # 白名单腐烂检查：白名单里的函数必须真的存在
        if strict_whitelist:
            for fn, why in sorted(PUSH_WHITELIST.items()):
                if fn not in seen_funcs:
                    findings.append(("FAIL", rel, 0,
                                     "白名单函数不存在（已改名或删除？）：" + fn + " - " + why))
    return findings


def check_onground(sources):
    """不变量 C。返回 (findings, 受门控的站点数)。"""
    findings = []
    n_gate = 0
    for rel, src in sorted(sources.items()):
        for i, line in enumerate(strip_line_comments(src)):
            if not RE_ONGROUND_ASSIGN.search(line):
                continue
            if RE_ONGROUND_DECL.match(line):
                # 包结构体的成员默认值：线格式默认值，不是"发送决策"，调用方可覆盖
                continue
            if GATE in line:
                n_gate += 1
                findings.append(("OK", rel, i + 1,
                                 "出站 on_ground 已由 " + GATE + " 门控（打开时回填服务端下发的真实值）"))
            else:
                findings.append(("FAIL", rel, i + 1,
                                 "出站 on_ground 写死成常量、未经 " + GATE + " 门控 => "
                                 "每一包都在告诉服务端「我站在地上」，服务端不会施加重力 => "
                                 "机器人悬空不掉落"))
    return findings, n_gate


def floors(sources):
    """返回 (write_total, push_total)，用于判断检查器是否真的看进了东西。"""
    n_w = n_p = 0
    for src in sources.values():
        lines = strip_line_comments(src)
        for line in lines:
            if RE_WRITE.search(line):
                n_w += 1
            if RE_PUSH.search(line):
                n_p += 1
    return n_w, n_p


def report(findings, n_files, n_write, n_push, ong_files=0, n_gate=0):
    fails = [f for f in findings if f[0] == "FAIL"]
    oks = [f for f in findings if f[0] == "OK"]
    n_wl = len([f for f in oks if f[3].startswith("白名单")])
    n_gate_ok = len([f for f in oks if GATE in f[3]])
    print("扫描源文件 = %d 个 | 位置写入点 = %d 处 | 推送点 = %d 处 | 白名单命中 = %d 处 | FAIL = %d 处"
          % (n_files, n_write, n_push, n_wl, len(fails)))
    print("on_ground 出站检查：扫描 %d 个文件，受门控 %d 处 / 报 OK %d 处（地板 = %d）"
          % (ong_files, n_gate, n_gate_ok, FLOOR_ONGROUND))
    if n_write < FLOOR_WRITE or n_push < FLOOR_PUSH:
        print("!! 自检失败：命中数低于地板值（write>=%d, push>=%d）—— 检查器可能没看进东西"
              % (FLOOR_WRITE, FLOOR_PUSH))
        fails = fails + [("FAIL", "(floor)", 0, "命中数低于地板值")]
    if n_gate < FLOOR_ONGROUND:
        print("!! 自检失败：受门控的 on_ground 出站点低于地板值 %d —— 检查器可能没看进东西"
              % FLOOR_ONGROUND)
        fails = fails + [("FAIL", "(floor)", 0, "on_ground 门控点数低于地板值")]
    for level, rel, ln, msg in sorted(findings, key=lambda x: (x[1], x[2])):
        print("  %-4s %s:%d  %s" % (level, rel, ln, msg))
    return 1 if fails else 0


def _read(rel):
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8", errors="replace").read()
    except OSError:
        return None


def collect_sources():
    txt = _read(TARGET)
    return {} if txt is None else {TARGET: txt}


def collect_onground_sources():
    out = {}
    for rel in C_TARGETS:
        txt = _read(rel)
        if txt is not None:
            out[rel] = txt
    return out


# ---------------------------------------------------------------------------
# 阳性/阴性对照
# ---------------------------------------------------------------------------
# 1) 修复前的形状：写了本地位置，既不回推也不写第二套存储
SHAPE_BEFORE = """\
void CallbackManager::onIDRespawn(ConnectInstance* ctx, const std::vector<uint8_t>& s) {
    if (lp) {
        lp->SetPosition(rs.Position, true);
        lp->readyPosDeltaDirty = true;
    }
}
"""

# 2) 修复后的形状
SHAPE_AFTER = """\
void CallbackManager::onIDRespawn(ConnectInstance* ctx, const std::vector<uint8_t>& s) {
    if (lp) {
        lp->SetPosition(rs.Position, true);
        lp->readyPosDeltaDirty = true;
        NeoSetLocalPlayerPos(rs.Position.x, rs.Position.y, rs.Position.z, -1);
        if (ci && Params::pos_sync) {
            ci->updateLocalPlayerStateOnServer();
        }
    }
}
"""

# 3) 白名单函数：服务端自己发起，只同步两套存储、不回推（合法）
SHAPE_WHITELISTED = """\
void CallbackManager::onChangeDimension(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    NeoSetLocalPlayerPos(pkt.Position.x, pkt.Position.y, pkt.Position.z, pkt.Dimension);
    lp->SetPosition(pkt.Position, true);
}
"""

# 4) 单向更新：只写 NeoLib 存储
SHAPE_HALF_STORE = """\
void CallbackManager::onIDRespawn(ConnectInstance* ctx, const std::vector<uint8_t>& s) {
    NeoSetLocalPlayerPos(1, 2, 3, -1);
}
"""

# 5) 空文件：一个命中的都没有 -> 必须被地板值拦住（不能"报 0 问题"就完事）
SHAPE_EMPTY = """\
void CallbackManager::onSomething(ConnectInstance* m_session, const std::vector<uint8_t>& p) {
    LOG(LOG_INFO, "nothing to see here");
}
"""

# 6) 注释里的假命中：必须被 strip_line_comments 剥掉
SHAPE_COMMENT_ONLY = """\
void CallbackManager::onIDRespawn(ConnectInstance* ctx, const std::vector<uint8_t>& s) {
    // 反例：localPlayer->position = x; 然后什么都不做（承重注释里的示例代码）
    LOG(LOG_INFO, "ok");
}
"""

# ---- 不变量 C 的对照样例 ----
# 7) 出站 on_ground 写死（改造前的真实形状）—— 必须 FAIL
SHAPE_ONGGROUND_HARDCODED = """\
void CallbackManager::runLoopAuthInput(ClientInstance* ctx) {
    PlayerAuthInput a;
    a.isOnGround = true;
}
"""

# 8) 出站 on_ground 经门控 —— 必须 0 FAIL
SHAPE_ONGGROUND_GATED = """\
void CallbackManager::runLoopAuthInput(ClientInstance* ctx) {
    PlayerAuthInput a;
    a.isOnGround = Params::pos_gravity ? lp->onGround : true;
}
"""

# 9) 包结构体的成员默认值：合法，不得报 FAIL
SHAPE_ONGGROUND_DECL = """\
class MovePlayer : public PacketBase {
public:
    bool OnGround = true;
    bool isOnGround = false;
};
"""

# 10) 注释里的 on_ground 反例：必须被剥掉
SHAPE_ONGGROUND_COMMENT = """\
void CallbackManager::runLoopAuthInput(ClientInstance* ctx) {
    // 反例：a.isOnGround = true;（承重注释）
    LOG(LOG_INFO, "ok");
}
"""

# 11) 局部变量声明（const 前缀）：MoveActorDelta 解析别的实体的形状，
#     不是"给要发出去的包赋值"，必须豁免 —— 否则误报。
SHAPE_ONGGROUND_LOCAL_DECL = """\
void CallbackManager::onMoveActorDelta(ConnectInstance* m_session, const std::vector<uint8_t>& data) {
    unsigned char flags = 0;
    const bool isOnGround = (flags & FLAG_ON_GROUND) != 0;
    (void)isOnGround;
}
"""

# 12) 行首静态方法**调用语句**（第 72 轮接线 StoreWorld 后的真实触发形状）：
#     它不得被当成函数头。若被当成函数头，宿主 span 会被截断 —— 回推那一行留在
#     前段（无写入 ⇒ 跳过），写入/存储留在名为 "StoreWorld" 的假函数里（不在白名单
#     ⇒ 报 FAIL）。故修复前 = 1 FAIL，修复后 = 0 FAIL。
SHAPE_CALL_STMT_HEAD = """\
void CallbackManager::onXYZ(ConnectInstance* m_session, const std::vector<uint8_t>& packet) {
    if (ci && Params::pos_sync) {
        ci->updateLocalPlayerStateOnServer();
    }
    EntityStateStore::StoreWorld(sg);
    lp->SetPosition(sg.PlayerPosition, true);
    NeoSetLocalPlayerPos(sg.PlayerPosition.x, sg.PlayerPosition.y, sg.PlayerPosition.z, -1);
}
"""


def selftest():
    def run(src):
        f, _ = check_onground({TARGET: src})
        return check_sources({TARGET: src}, strict_whitelist=False) + f

    # 每个样例只断言「FAIL 条数」；地板值单独用一个样例验（片段本来就没有真实文件的规模）
    cases = [
        ("修复前的缺陷形状（只写本地、不回推、不同步存储）", SHAPE_BEFORE, 2),
        ("修复后的形状（两套存储 + 回推）", SHAPE_AFTER, 0),
        ("白名单函数（服务端发起，不回推）", SHAPE_WHITELISTED, 0),
        ("只写 NeoLib 存储（单向更新）", SHAPE_HALF_STORE, 1),
        ("空文件（不应产生任何 FAIL，但地板必须拦住它）", SHAPE_EMPTY, 0),
        ("注释里的假命中（必须剥掉）", SHAPE_COMMENT_ONLY, 0),
        ("[C] 出站 on_ground 写死常量（改造前的形状）", SHAPE_ONGGROUND_HARDCODED, 1),
        ("[C] 出站 on_ground 已受门控", SHAPE_ONGGROUND_GATED, 0),
        ("[C] 包结构体成员默认值（合法，不得报）", SHAPE_ONGGROUND_DECL, 0),
        ("[C] 注释里的 on_ground 反例（必须剥掉）", SHAPE_ONGGROUND_COMMENT, 0),
        ("[C] 局部变量声明 const bool isOnGround（豁免）", SHAPE_ONGGROUND_LOCAL_DECL, 0),
        ("行首静态方法调用语句不得当函数头", SHAPE_CALL_STMT_HEAD, 0),
    ]
    bad = 0
    for name, src, want_fail in cases:
        f = run(src)
        n_fail = len([x for x in f if x[0] == "FAIL"])
        ok = (n_fail == want_fail)
        print("  %s  %-46s FAIL=%d(want %d)"
              % ("PASS" if ok else "FAIL", name, n_fail, want_fail))
        if not ok:
            bad += 1
            for level, rel, ln, msg in f:
                if level == "FAIL":
                    print("        -> " + msg)

    # 地板值：空片段必须被判为「没看进东西」，否则"0 问题"没有意义
    n_w, n_p = floors({TARGET: SHAPE_EMPTY})
    floor_hit = (n_w < FLOOR_WRITE or n_p < FLOOR_PUSH)
    print("  %s  %-46s write=%d push=%d -> 地板命中=%s"
          % ("PASS" if floor_hit else "FAIL", "地板值能拦住「什么都没扫到」", n_w, n_p, floor_hit))
    if not floor_hit:
        bad += 1

    # 不变量 C 的地板：片段里只有一个受门控点，必须低于地板 -> 应被拦住
    _, n_gate = check_onground({TARGET: SHAPE_ONGGROUND_GATED})
    gate_floor_hit = (n_gate < FLOOR_ONGROUND)
    print("  %s  %-46s gate=%d(%d) -> 地板命中=%s"
          % ("PASS" if gate_floor_hit else "FAIL", "地板值能拦住「on_ground 一个点都没扫到」",
             n_gate, FLOOR_ONGROUND, gate_floor_hit))
    if not gate_floor_hit:
        bad += 1

    total = len(cases) + 2
    print("自检：%d/%d 通过" % (total - bad, total))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    src = collect_sources()
    ong = collect_onground_sources()
    findings = check_sources(src)
    ong_findings, n_gate = check_onground(ong)
    n_w, n_p = floors(src)
    return report(findings + ong_findings, len(src), n_w, n_p, len(ong), n_gate)


if __name__ == "__main__":
    sys.exit(main())
