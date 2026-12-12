# -*- coding: utf-8 -*-
# ============================================================================
#  _gen_text_packet_cases —— 生成 TextPacket(9) 等价对照的 C++ 用例表
# ============================================================================
#  【真身】Launcher/Vector-Android-Launcher/source/proton.py 的
#          `_read_string_safe` + `_on_text_packet`（AST **逐字抽取**后 exec）。
#  【被测】application/Packets/Text.cpp::Text::Deserializ
#
#  期望值**不手写**：全部由真身函数真实执行产出 —— 从真身触发的两个事件里取
#    · OnTextPacket 的 event_data dict（8 个字段，完整口径）
#    · on_text 的 4 参（交叉断言：必须与 dict 的对应字段一致）
#
#  ⚠ 真身 `pkt` 是**闭源 C 扩展**（source/ 目录下只有 RC4/init/proton/redirect/umsgpack），
#    无法逐字取证，只能注入语义等价的桩。桩的两条假设（已在下方向 C++ 侧独立对齐）：
#      ① `unpack('b?')` = 1 字节有符号 + 1 字节 bool，返回 (值..., 新偏移)；
#      ② `unpack('v')` = varint（MC 协议的 count 都是 varint；`_read_string_safe`
#         用的 read_varint 也印证作者按 varint 处理长度）。
#    因此**依赖 'v' 的用例（2/3/4/10 组）记为弱证据**；不依赖 'v' 的（0/1/5/6/7/8 组）
#    为强证据。C++ 侧用的是 BinaryReader::ReadVarUInt（独立实现），两侧不共享桩。
#
#  ⚠ type==9(OBJECT) **不做对照**：真身对 9 不读任何字段（落到尾部三字段），而 Vector
#    线上跑通的格式是「长度前缀 source + 长度前缀内容」—— 二者不可比，脚本显式跳过。
#
#  用法：python tools/_gen_text_packet_cases.py > tools/_text_packet_cases.inc
#  退出码：0 = 生成成功；1 = 真身抽取/执行失败或自检未过。
# ============================================================================

import ast
import os
import sys

try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass

REAL = "E:/source_code/Vector_312/Launcher/Vector-Android-Launcher/source/proton.py"

# 需要从真身抽取的顶层符号
WANT_CONST_PREFIX = ("TEXT_",)
WANT_FUNCS = ("_log", "_read_string_safe", "_on_text_packet")


# ---------------------------------------------------------------------------
# 真身抽取
# ---------------------------------------------------------------------------
def extract_real_source(path):
    with open(path, "r", encoding="utf-8") as f:
        src = f.read()
    tree = ast.parse(src)
    chunks = []
    for node in tree.body:
        if isinstance(node, ast.Assign):
            names = [t.id for t in node.targets if isinstance(t, ast.Name)]
            if names and all(n.startswith(WANT_CONST_PREFIX) for n in names):
                chunks.append(ast.get_source_segment(src, node))
        elif isinstance(node, ast.FunctionDef) and node.name in WANT_FUNCS:
            chunks.append(ast.get_source_segment(src, node))
    got = set()
    for node in tree.body:
        if isinstance(node, ast.FunctionDef) and node.name in WANT_FUNCS:
            got.add(node.name)
    missing = [n for n in WANT_FUNCS if n not in got]
    if missing:
        raise RuntimeError("真身缺少函数: %r" % (missing,))
    if not chunks:
        raise RuntimeError("真身抽取为空")
    return "\n\n".join(chunks)


# ---------------------------------------------------------------------------
# `pkt` 桩（语义见文件头两条假设）
# ---------------------------------------------------------------------------
class PktStub:
    @staticmethod
    def read_varint(data, off):
        result = 0
        shift = 0
        while True:
            if off >= len(data):
                raise ValueError("varint eof")
            b = data[off]
            off += 1
            result |= (b & 0x7F) << shift
            if not (b & 0x80):
                break
            shift += 7
            if shift > 63:
                raise ValueError("varint too long")
        return result, off

    @staticmethod
    def remaining(data, off):
        return len(data) - off if off < len(data) else 0

    @staticmethod
    def read_bytes(data, off, n):
        if n < 0 or off + n > len(data):
            raise ValueError("read_bytes eof")
        return bytes(data[off:off + n]), off + n

    @staticmethod
    def unpack(fmt, data, off):
        vals = []
        for c in fmt:
            if c == "b":
                if off >= len(data):
                    raise ValueError("byte eof")
                v = data[off]
                off += 1
                if v >= 128:
                    v -= 256
                vals.append(v)
            elif c == "?":
                if off >= len(data):
                    raise ValueError("bool eof")
                vals.append(data[off] != 0)
                off += 1
            elif c == "v":
                v, off = PktStub.read_varint(data, off)
                vals.append(v)
            elif c == "s":
                n, off = PktStub.read_varint(data, off)
                raw, off = PktStub.read_bytes(data, off, n)
                vals.append(raw.decode("utf-8", "replace"))
            else:
                raise ValueError("unsupported fmt code %r" % c)
        return tuple(vals) + (off,)


class EngineStub:
    def __init__(self):
        self.calls = []

    def trigger(self, name, args):
        self.calls.append((name, args))


# ---------------------------------------------------------------------------
# 字节构造（与 packet_text 的线格式一致）
# ---------------------------------------------------------------------------
def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            break
    return bytes(out)


def mp_str(text):
    """长度前缀(varint) + UTF-8 字节。"""
    b = text.encode("utf-8")
    return varint(len(b)) + b


def mk_text(mt, nt, body, tail=None):
    data = bytes([mt & 0xFF, 1 if nt else 0]) + body
    if tail is not None:
        data += mp_str(tail[0]) + mp_str(tail[1]) + mp_str(tail[2])
    return data


# ---------------------------------------------------------------------------
# 用例集
# ---------------------------------------------------------------------------
CHAT, WHISPER, ANNOUNCE = 1, 7, 8
RAW, TIP, SYSTEM = 0, 5, 6
TRANS, POPUP, JUKEBOX, COMMAND = 2, 3, 4, 10

TAIL_EMPTY = ("", "", "")
TAIL_FULL = ("12345", "pcid-abc", "filtered!")

CASES = []


def add(name, data):
    CASES.append((name, data))


# --- 强证据组（不依赖 'v'）---
add("chat_basic", mk_text(CHAT, False, mp_str("Alice") + mp_str("hello world"), TAIL_FULL))
add("chat_no_tail", mk_text(CHAT, False, mp_str("Alice") + mp_str("hello")))
add("chat_empty_source", mk_text(CHAT, False, mp_str("") + mp_str("body"), TAIL_EMPTY))
add("chat_empty_message", mk_text(CHAT, False, mp_str("Bob") + mp_str(""), TAIL_EMPTY))
add("chat_unicode", mk_text(CHAT, False, mp_str("玩家甲") + mp_str("你好，世界"), TAIL_EMPTY))
add("chat_needs_translation", mk_text(CHAT, True, mp_str("A") + mp_str("B"), TAIL_EMPTY))
add("whisper_command_block", mk_text(WHISPER, False, mp_str("§rCommandBlock") + mp_str("done"), TAIL_EMPTY))
add("announcement", mk_text(ANNOUNCE, False, mp_str("[Server]") + mp_str("restart in 5m"), TAIL_EMPTY))
add("raw_text", mk_text(RAW, False, mp_str("raw line"), TAIL_EMPTY))
add("raw_no_tail", mk_text(RAW, False, mp_str("raw only")))
add("tip_actionbar", mk_text(TIP, False, mp_str("tip text"), TAIL_EMPTY))
add("system_message", mk_text(SYSTEM, False, mp_str("system msg"), TAIL_EMPTY))
add("tail_xuid_only", mk_text(RAW, False, mp_str("m"), ("xuid-1", "", "")))
add("tail_two_fields", mk_text(RAW, False, mp_str("m"), ("x", "p", "")))
add("header_only", mk_text(RAW, False, b""))          # 无 message（截断包）

# --- 弱证据组（依赖 'v' = varint 的假设）---
add("translation_no_params", mk_text(TRANS, False, mp_str("%death.attack") + varint(0), TAIL_EMPTY))
add("translation_params", mk_text(TRANS, False, mp_str("%key") + varint(2) + mp_str("a") + mp_str("bb"), TAIL_EMPTY))
add("popup", mk_text(POPUP, False, mp_str("%popup") + varint(1) + mp_str("x"), TAIL_EMPTY))
add("jukebox", mk_text(JUKEBOX, False, mp_str("record.cat") + varint(0), TAIL_EMPTY))
add("command_success", mk_text(COMMAND, False,
                               mp_str("commands.give.success") + varint(3) +
                               mp_str("Steve") + mp_str("diamond") + mp_str("1"), TAIL_EMPTY))
add("command_no_params", mk_text(COMMAND, False, mp_str("commands.help") + varint(0), TAIL_EMPTY))
add("command_one_param", mk_text(COMMAND, False, mp_str("commands.tp.success") + varint(1) + mp_str("T"), TAIL_EMPTY))
# 声明 5 个参数但只给 2 个 ⇒ 两侧都必须在 remaining()<=0 时 break（不得越界）
add("params_truncated", mk_text(COMMAND, False, mp_str("k") + varint(5) + mp_str("p1") + mp_str("p2"), TAIL_EMPTY))
add("translation_with_tail", mk_text(TRANS, False, mp_str("%k") + varint(1) + mp_str("v"), TAIL_FULL))
add("params_unicode", mk_text(COMMAND, False,
                              mp_str("%cmd") + varint(2) + mp_str("中文参数") + mp_str("emoji-§c"), TAIL_EMPTY))


# ---------------------------------------------------------------------------
# 真身执行 -> 期望行
# ---------------------------------------------------------------------------
def run_real(ns, data):
    """执行真身 _on_text_packet，返回 (期望行, on_text 四元组)。"""
    eng = EngineStub()
    ns["engine"] = eng
    ns["_on_text_packet"](data)
    ev_dict = None
    four = None
    for name, args in eng.calls:
        if name == "OnTextPacket":
            ev_dict = args[0]
        elif name == "on_text":
            four = args
    if ev_dict is None or four is None:
        raise RuntimeError("真身未触发预期事件")
    # 交叉断言：on_text 的 4 参与 dict 必须自洽
    src, msg, mt, params = four
    if (src, msg, mt, list(params)) != (ev_dict["source_name"], ev_dict["message"],
                                        ev_dict["type"], list(ev_dict["parameters"])):
        raise RuntimeError("真身两个事件不自洽: on_text=%r dict=%r" % ((src, msg, mt, params), ev_dict))
    row = "|".join([
        str(ev_dict["type"]),
        "1" if ev_dict["needs_translation"] else "0",
        ev_dict["source_name"].encode("utf-8").hex(),
        ev_dict["message"].encode("utf-8").hex(),
        ",".join(p.encode("utf-8").hex() for p in ev_dict["parameters"]),
        ev_dict["xuid"].encode("utf-8").hex(),
        ev_dict["platform_chat_id"].encode("utf-8").hex(),
        ev_dict["filtered_message"].encode("utf-8").hex(),
    ])
    return row, (src, msg, mt, list(params))


def cxx_escape(s):
    return s.replace("\\", "\\\\").replace('"', '\\"')


def main():
    if not os.path.exists(REAL):
        print("ERROR: 真身不存在: %s" % REAL, file=sys.stderr)
        return 1
    src = extract_real_source(REAL)

    ns = {
        "pkt": PktStub,
        "LOG_INFO": 1, "LOG_WARN": 2, "LOG_ERROR": 4,
        "mod_log": type("M", (), {"log": staticmethod(lambda *a, **k: None)}),
    }
    exec(compile(src, "<proton.py:extracted>", "exec"), ns)

    lines = []
    lines.append("// 由 tools/_gen_text_packet_cases.py 自动生成 —— 请勿手工编辑。")
    lines.append("// 期望值 = 真身 proton.py::_on_text_packet 真实执行的产物（AST 逐字抽取 + 桩注入）。")
    lines.append("//")
    lines.append("// 期望行格式：type|nt|src_hex|msg_hex|params_hex(逗号)|xuid_hex|pcid_hex|fmsg_hex")
    lines.append("")
    lines.append("struct TextCase {")
    lines.append("    const char* name;")
    lines.append("    const char* payload_hex;")
    lines.append("    const char* expect;")
    lines.append("};")
    lines.append("")
    lines.append("static const TextCase kTextCases[] = {")

    names = set()
    for name, data in CASES:
        if name in names:
            raise RuntimeError("用例名重复: %s" % name)
        names.add(name)
        row, _four = run_real(ns, data)
        lines.append('    { "%s", "%s",\n      "%s" },'
                     % (cxx_escape(name), data.hex(), cxx_escape(row)))

    lines.append("};")
    lines.append("static const size_t kTextCaseCount = sizeof(kTextCases) / sizeof(kTextCases[0]);")
    lines.append("")

    out = "\n".join(lines)
    sys.stdout.write(out)
    print("\n# generated %d cases" % len(CASES), file=sys.stderr)
    if len(CASES) < 20:
        print("ERROR: 用例数不足（%d），对照面塌陷" % len(CASES), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
