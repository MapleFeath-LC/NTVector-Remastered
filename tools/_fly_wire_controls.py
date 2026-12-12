# -*- coding: utf-8 -*-
"""对「PlayerAuthInput 线格式取证」做对照实验（negative controls）。

为什么必须有这一层：`.workbuddy/_check_proto.py` 报 `FAIL=0` 时，有两种可能 ——
    ① 帧真的对上了；
    ② 检查器根本没在看（解析不到就静默跳过，或判据空转）。
本脚本用**已知有病的输入**把 ② 排除掉：每条对照都必须得到预期的失败/区分结果，
对照本身也不能是空跑（CAP 行会回显实际观测值）。

用法：
    python tools/_fly_wire_controls.py
产物：
    tools/_fly_wire_controls.txt
"""
import io
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, ".workbuddy"))

import _check_proto as cp  # noqa: E402

REPORT = os.path.join(ROOT, "tools", "_fly_wire_report.txt")
OUT = os.path.join(ROOT, "tools", "_fly_wire_controls.txt")


def read_frames(path):
    frames = {}
    with io.open(path, "rb") as fh:
        for raw in fh:
            line = raw.decode("utf-8", "replace").strip()
            if not line or line.startswith("---"):
                continue
            parts = line.split()
            if len(parts) == 2 and all(ch in cp.HEXDIGITS for ch in parts[1]):
                frames[parts[0]] = parts[1]
    return frames


def leb128(value):
    out = bytearray()
    while True:
        b = value & 0x7F
        value >>= 7
        if value:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def inputdata_span(hexstr):
    """返回 (起, 止) 半开区间，覆盖帧里 input_data 这个 varint 的字节。"""
    c = cp.Cur(bytes.fromhex(hexstr))
    cp.rd_varuint(c)                      # 包 ID
    fields = cp.TYPES["packet_player_auth_input"][1]
    start = end = None
    for f in fields:
        name = f.get("name")
        if name == "input_data":
            start = c.i
            cp.decode(c, f["type"], {})
            end = c.i
            break
        cp.decode(c, f["type"], {})
    if start is None:
        raise ValueError("帧里找不到 input_data")
    return start, end


def splice(hexstr, value):
    b = bytearray(bytes.fromhex(hexstr))
    s, e = inputdata_span(hexstr)
    return (bytes(b[:s]) + leb128(value) + bytes(b[e:])).hex()


def main():
    frames = read_frames(REPORT)
    if not frames:
        print("读不到任何帧：%s" % REPORT)
        return 2
    lines = []
    fails = []

    def emit(s):
        lines.append(s)
        print(s)

    def expect(cond, label, cap):
        # cap（实际观测值）必须一起回显 —— 否则无法判断对照是不是空跑。
        counters[0] += 1
        if cond:
            counters[1] += 1
        else:
            fails.append(label)
        emit("    %s %-46s | %s" % ("OK  " if cond else "BAD ", label, cap))

    counters = [0, 0]

    cp._init_netease_variants()

    emit("=" * 78)
    emit("PlayerAuthInput 线格式对照实验（negative controls）")
    emit("帧来源: tools/_fly_wire_report.txt（%d 个用例）" % len(frames))
    emit("=" * 78)

    base = frames.get("pai_inputdata_empty")
    b43 = frames.get("pai_bit43_only")

    # ---- C0 LEB128 编码器自校验：用帧里已有的值回编，必须逐字节复现 ----
    emit("\n[C0] LEB128 编码器自校验（回编 input_data 原值，必须与 C++ 输出逐字节相同）")
    for nm, hx in sorted(frames.items()):
        s, e = inputdata_span(hx)
        orig = hx[s * 2:e * 2]
        val = cp.rd_varuint(cp.Cur(bytes.fromhex(hx)[s:e]))
        again = leb128(val).hex()
        expect(orig == again, nm, "orig=%s reenc=%s val=%d" % (orig, again, val))

    # ---- C1 去掉网易扩展块：vanilla 表必须报「剩 13 字节」 ----
    emit("\n[C1] 判据敏感性：只按 vanilla 表校验（--no-ext 等价），应报布局不匹配")
    cp.NETEASE_VARIANTS["player_auth_input"] = None
    lefts = []
    for nm, hx in sorted(frames.items()):
        ok, msg = cp.check(nm, bytes.fromhex(hx))
        if ok:
            lefts.append("PASS(!)")
        else:
            lefts.append(msg.split("剩 ")[-1].split(" 字节")[0] if "剩 " in msg else msg)
    expect(all(x == "13" for x in lefts),
           "12 个用例全部应在 netease_unknown3 处错位、剩 13 字节",
           "leftovers=%s" % sorted(set(lefts)))
    cp._init_netease_variants()

    # ---- C2 截掉 1 字节：必须失败（证明「恰好读完」不是空话） ----
    emit("\n[C2] 截断 1 字节：必须 FAIL")
    ok, msg = cp.check("truncated", bytes.fromhex(base[:-2]))
    expect(not ok, "去掉末尾 1 字节", msg)

    # ---- C3 追加 1 字节：必须失败 ----
    emit("\n[C3] 追加 1 字节：必须 FAIL")
    ok, msg = cp.check("padded", bytes.fromhex(base + "00"))
    expect(not ok, "末尾追加 1 字节", msg)

    # ---- C4 位号可区分性：把 bit43 换成相邻的 bit44，解出的名字必须随之改变 ----
    emit("\n[C4] 位号可区分性：bit43(stop_flying) -> bit44(received_server_data)")
    mutated = splice(b43, 1 << 44)
    ok, msg = cp.check("bit44_instead_of_bit43", bytes.fromhex(mutated))
    got44 = '"received_server_data": true' in msg and '"stop_flying"' not in msg
    expect(ok and got44, "布局仍合法，但位名必须变成 received_server_data",
           "ok=%s 含received_server_data=%s 含stop_flying=%s"
           % (ok, '"received_server_data"' in msg, '"stop_flying"' in msg))

    # ---- C5 位号越界：置 vanilla 的 bit45(client_predicted_vehicle) ----
    #      该位会打开一个条件块（vec2f + zigzag64 = 16 字节），帧里没有 ⇒ 必须 FAIL。
    #      这条同时验证「switch 的点号比较名真的被解析到了」——
    #      在补上 input_data.* 路径铺开之前，这类比较恒判 void，本条会**错误地 PASS**。
    emit("\n[C5] 点号 switch 生效性：置 bit45(client_predicted_vehicle) 必须 FAIL")
    mutated = splice(base, 1 << 45)
    ok, msg = cp.check("bit45_opens_vehicle_block", bytes.fromhex(mutated))
    expect(not ok, "置 bit45 打开 client_predicted_vehicle 条件块", msg)

    emit("\n" + "-" * 78)
    emit("对照结果：%d/%d 通过%s" % (counters[1], counters[0],
                                   "" if not fails else "   未通过: %s" % fails))
    with io.open(OUT, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
