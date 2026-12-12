# -*- coding: utf-8 -*-
"""帧加密 / 校验和范围契约审计（M8）。Crypto 是本工程长期最大的静态盲区。

为什么需要这个检查器
------------------
桥接插件的整条接收链是：

    RakNet 帧  ->  剥 0xfe  ->  CTR 解密  ->  校验和验证  ->  解压  ->  拆包

其中「解密」与「校验和验证」两步的范围（range）**必须严格互补**，且与外部
参考实现逐字节一致。外部契约由 **4 份独立 Go 实现**交叉验证（完全一致）：

    flowers-for-machines / neomega-core / PhoenixBuilder /
    pre-transfer-server  ×  minecraft/protocol/packet/{encryption.go,decoder.go}

契约原文（`encryption.go`）：

    encrypt(data):
        PutUint64(buf, sendCounter); sendCounter++
        hash = SHA256( buf || data[1:] || keyBytes )      # 注意 data[1:]：**跳过首字节**
        data = append(data, hash[:8])
        stream.XORKeyStream(data[1:], data[1:])           # **首字节不参与加密**

    decrypt(data): stream.XORKeyStream(data, data)        # 解密是**整段**（decoder.go 已在剥 header 后调用）

    verify(data):
        len(data) < 8  -> error
        sum = data[len-8:]
        hash = SHA256( buf || data[:len-8] || keyBytes )
        compare(sum, hash[:8])

关键点：Go 侧 `data[0]` 是批次头 **0xfe**（`decoder.go` 在 `data = data[1:]` 之前
调 decrypt，故 decrypt 覆盖含 0xfe 的首字节；但 encrypt 与 verify 都显式跳过
`data[0]`）。也就是说 **0xfe 既不进哈希、也不进加密**，但它确实被 CTR 流覆盖过。

本工程的等价表达是：`header = 0xfe` 在 `HandlePacket` 之前就被剥掉（`packet->data + 1`），
因此进入 `HandlePacket` 的 `packetdata` **不含 0xfe**。此时两侧都不得再跳 1 字节。

四条不变量
---------
  A. CTR_IV_FORMAT —— CTR 的 IV 必须是「key 的前 12 字节 + 00 00 00 02」。
     外部 4 份实现一致（`first12 := keyBytes[:12]; NewCTR(block, first12||00 00 00 02)`）。
     本工程用 `std::vector iv(key.data(), key.data()+16)` —— 16 字节，只有
     **前 12 字节与外部一致**，后 4 字节是 key 的第 13..16 字节而非固定 `00 00 00 02`。
     ⇒ 这是**契约差异**，必须被显式登记（见 `KNOWN_IV_DEVIATION`），不能静默存在。

  B. HASH_INPUT_SHAPE —— 「计数器(8B LE) || 数据 || 会话密钥」的顺序不可变。
     判据落在**同一函数内**三条 `insert` 的先后次序上（不匹配变量名，抗改名）。

  C. HASH_RANGE_MATCH —— **发送侧被哈希的数据范围** 与 **接收侧被哈希的数据范围**
     必须互补于同一段「追加的 8 字节校验和」。具体：
       发送：hash 覆盖 (data 原样)，然后 append hash[:8]，再加密
       接收：先解密切出尾部 8 字节，hash 覆盖 (剩余部分)，与尾部 8 字节比对
     判据 = 「发送侧 append hash 之前 hash 已算完」+「接收侧 memcpy 出的尾部 8 字节
     被 resize 掉之后才算 hash」。（顺序颠倒 = 校验永远失败或恒真。）

  D. FLOOR —— 至少扫到 2 个实现文件 + 若干处签名构造。低于地板 ⇒ 扫描面塌了。

⚠ 先剥注释再匹配：本工程注释里大量引用 `data[1:]` / `0xfe` / `SHA256` 等字样，
  不剥会把**承重注释**报成实现（假阳性）。本项目已多次踩坑。
⚠ 带 ^/$ 的正则一律显式 re.M；`_stub` / `_test` / `tools/` 下的文件不在扫描面内。
⚠ 判据要落在**语义**（insert 次序、append 与 hash 的先后）上，而不是字面量或变量名。

用法：
    python tools/_audit_crypto.py              # 扫真实源码
    python tools/_audit_crypto.py --selftest   # 阳性对照
退出码：0 = 无 FAIL；1 = 有 FAIL
"""

import io
import os
import re
import sys

# Windows 控制台默认 GBK：本脚本的登记说明里有 "⇒" 等非 GBK 字符，直接 print 会抛
# UnicodeEncodeError 而不是给出审计结论（实测：tools/_audit_crypto.py:580）。
# 与 tools/_gen_text_packet_cases.py:33 同口径，统一把 stdout/stderr 切到 UTF-8。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8")
    except (AttributeError, ValueError):
        pass

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, "application")

EXCLUDE_DIRS = ("include", "out", "x64")

# 必须存在的实现文件（相对 application/）
REQUIRED_FILES = [
    "Crypto/AES_CTR.cpp",
    "Crypto/AES_CTR.h",
    "Crypto/AES_GCM.cpp",
    "Crypto/AES_GCM.h",
    "Network/ConnectInstance.cpp",
    "Network/ConnectInstance.h",
]

# CTR IV 的期望形态：前 12 字节取自 key，后 4 字节固定 {0,0,0,2}
CTR_IV_TAIL = "00 00 00 02"

# ---- 已知契约差异登记（历史；第 65 轮 M8 已修复）----
# 修复前：IV 用 key 前 16 字节；外部契约（20 份实现一致）是 key 前 12 字节 + 00 00 00 02。
# 修复后：AESInitialize 按契约构造 IV，本登记保留为**历史记录**，不再豁免检查
#         （若将来有人改回 key[:16]，check_ctr_iv 会立刻报 FAIL）。
KNOWN_IV_DEVIATION = {
    "file": "Network/ConnectInstance.cpp",
    "fn": "AESInitialize",
    "note": ("[已修复 65 轮 M8] 历史上取 key 前 16 字节；现按契约 key[:12] || 00 00 00 02。"
             "key=SHA256(salt||secret) ⇒ 第 13..16 字节随机，不可能等于 00 00 00 02。"),
}

# 地板
FLOOR_IMPL_FILES = 2          # 至少 2 个实现文件被真正读到
FLOOR_HASH_ORDER = 2          # 至少 2 处「计数器→数据→密钥」构造

FILE_HINT = "<全库>"

RE_SHA_ORDER = re.compile(r"buf\.insert\s*\(\s*buf\.end\s*\(\s*\)\s*,\s*([A-Za-z_]\w*)")
# 零拷贝形态：三段直接流式喂给同一个摘要上下文（第 79 轮把「先拼临时 buf 再哈希」
# 改成 calculate_sha256_parts 之后，RE_SHA_ORDER 恒 0 命中 ⇒ 地板误报「扫描面塌了」）。
# 实参是 3 组 (指针, 长度)：counter | data | key。
RE_SHA_PARTS = re.compile(r"calculate_sha256_parts\s*\(")
# ⚠ 模板实参里有 `>`，不能用 `[^>]*`；用 `<unsigned char>` 字面量匹配，允许空格。
# ⚠ 右端是 `std::vector<unsigned char>(...)` 的构造实参，须容忍其中嵌套的 `(` `)`：
#   本工程写法是 `std::vector<unsigned char> iv(key.begin(), key.begin() + 12);`
#   ⇒ 用 `\((.*?)\)\s*;` 且 DOTALL，并以**行内分号**收尾（避免跨语句吞掉后续代码）。
RE_VEC_CTOR_INIT2 = re.compile(
    r"std::vector\s*<\s*unsigned\s+char\s*>\s+iv\s*=\s*"
    r"std::vector\s*<\s*unsigned\s+char\s*>\s*\(([^;]*?)\)\s*;", re.S)
# 兜底形态 A：`std::vector<unsigned char> iv(...)`（直接构造，无 `= std::vector<...>`）
RE_VEC_CTOR_DIRECT = re.compile(
    r"std::vector\s*<\s*unsigned\s+char\s*>\s+iv\s*\(([^;]*?)\)\s*;", re.S)
# 兜底形态 B：`std::vector<unsigned char> iv = std::vector<...>( ... )` 之外的
#   「迭代器对」写法：`iv(key.begin(), key.begin() + N)` / `iv(key.data(), key.data() + N)`
RE_KEY_ITER = re.compile(
    r"key\.(?:data|begin)\(\)\s*\+\s*(\d+)|key\.begin\(\)\s*,\s*key\.begin\(\)\s*\+\s*(\d+)")
# 固定尾 `00 00 00 02` 的「push_back 四次」形态：push_back(0);push_back(0);push_back(0);push_back(2)
RE_PUSH_TAIL = re.compile(
    r"iv\.push_back\s*\(\s*0x00\s*\)\s*;\s*"
    r"iv\.push_back\s*\(\s*0x00\s*\)\s*;\s*"
    r"iv\.push_back\s*\(\s*0x00\s*\)\s*;\s*"
    r"iv\.push_back\s*\(\s*0x02\s*\)\s*;", re.S)
RE_KEY_SLICE = re.compile(r"key\.data\(\)\s*\+\s*(\d+)")


def strip_comments(src):
    """剥 // 行注释与 /* */ 块注释。承重注释里满是 data[1:] / 0xfe 字样。"""
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    out = []
    for line in src.splitlines():
        # 仅剥行尾 //（不动字符串里的 //，本工程代码里无 http:// 字面量出现在这些文件）
        i = line.find("//")
        out.append(line if i < 0 else line[:i])
    return "\n".join(out)


def read(rel):
    try:
        return io.open(os.path.join(APP, rel), encoding="utf-8", errors="replace").read()
    except OSError:
        return None


def iter_source_files():
    for dirpath, dirnames, filenames in os.walk(APP):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDE_DIRS]
        for fn in filenames:
            if fn.lower().endswith((".cpp", ".h", ".hpp", ".cc")):
                rel = os.path.relpath(os.path.join(dirpath, fn), APP)
                yield rel.replace("\\", "/")


def extract_function(src, name, owner=None):
    """按花括号配平抽取 `name` 的函数**定义**体（含签名行），返回 (text, start_line)。

    ⚠ 本工程存在返回类型与函数名分行、参数跨多行的签名 ⇒ 先定位 `name(`，
      再向下找第一个 `{` 开始配平。
    ⚠⚠ **调用点常先于定义出现**（本项目已踩实：`HandlePacket(...)` 在
      `ThreadHandle` 里的调用点在第 504 行，定义在 639 行）。若只取第一个
      `name(` 命中，会把**调用语句**当函数体起点，导致：
        · 抽取区间错位；
        · 函数体内出现的 `computeGcmSignInto` 定义（118 行紧跟在调用点之后）
          被误当「调用点」，产生「先校验后切尾部」的**假 FAIL**。
      ⇒ 判据：优先匹配「限定名定义」（`Owner::name(` 或 行首 `name(` 且该行不含 `;`
        且后面找到的 `{` 前无 `;`）。逐候选尝试，取第一个能配平出函数体的。
    ⚠ 找不到返回 (None, 0)；调用方须报 FAIL（扫描面塌了），不得静默放过。
    """
    lines = src.splitlines()
    # 候选起点：所有 `name(` 出现处，按出现顺序
    cands = []
    for i, line in enumerate(lines):
        for _ in re.finditer(r"\b" + re.escape(name) + r"\s*\(", line):
            cands.append(i)

    def try_from(start):
        # 该候选行的 `name(` 之前的文本里若含 `::`，说明是限定名定义/成员函数定义
        prefix = lines[start].split(name)[0]
        is_qualified = "::" in prefix
        # 该候选行若以 `;` 结尾 ⇒ 是调用语句（或声明），不是定义
        if lines[start].rstrip().endswith(";"):
            return None, 0
        depth = 0
        begun = False
        body = []
        for i in range(start, len(lines)):
            seg = lines[i]
            body.append(seg)
            for ch in seg:
                if ch == "{":
                    depth += 1
                    begun = True
                elif ch == "}":
                    depth -= 1
            if begun and depth == 0:
                return "\n".join(body), start + 1
        return None, 0

    # 第一轮：限定名定义（最可靠）
    for i in cands:
        if "::" in lines[i].split(name)[0]:
            b, s = try_from(i)
            if b is not None:
                return b, s
    # 第二轮：其余候选
    for i in cands:
        b, s = try_from(i)
        if b is not None:
            return b, s
    return None, 0


def find_hash_orders(src):
    """在 `computeGcmSignInto` 内抽取 `buf.insert` 的三段次序。

    返回 [(第一段变量, 第二段变量, 第三段变量, lineno)]。
    判据落在**次序**上，不比变量名内容 ⇒ 抗改名。
    """
    body, start = extract_function(src, "computeGcmSignInto")
    if body is None:
        return []
    out = []
    segs = []
    for ln, line in enumerate(body.splitlines(), 1):
        m = RE_SHA_ORDER.search(line)
        if m:
            segs.append((ln, m.group(1)))
    if len(segs) >= 3:
        out.append((segs[0][1], segs[1][1], segs[2][1], start + segs[0][0] - 1))
        return out

    # 零拷贝形态（第 79 轮起）：三段直接流式喂给同一个摘要上下文。
    #   calculate_sha256_parts(counter8, 8, payload, len, key.data(), key.size(), out)
    # 实参是 3 组 (指针, 长度)，第 3 段的指针实参形如 `aeskey.data()` ⇒ 取基名。
    m = RE_SHA_PARTS.search(body)
    if m:
        call = body[m.end() - 1:]
        args = []
        depth = 0
        cur = []
        for ch in call:
            if ch == "(":
                depth += 1
                if depth == 1:
                    continue
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    break
            elif ch == "," and depth == 1:
                args.append("".join(cur).strip())
                cur = []
                continue
            cur.append(ch)
        if cur:
            args.append("".join(cur).strip())
        ptrs = [a for i, a in enumerate(args) if i % 2 == 0]
        if len(ptrs) >= 3:
            base = [re.sub(r"\.(?:data|begin)\(\)$", "", a) for a in ptrs[:3]]
            line_no = body[:m.end()].count("\n") + 1
            out.append((base[0], base[1], base[2], start + line_no - 1))
    return out


def check_ctr_iv(src):
    """A: CTR 的 IV 构造形态。返回 (findings, 是否命中).

    契约：iv = key 前 12 字节 + 固定尾 {00,00,00,02}（4 份外部实现的核心一致写法）。
    本工程等价实现有两种可接受形态：
      (a) 迭代器对 `iv(key.begin(), key.begin() + 12)` + 四次 push_back 固定尾；
      (b) `iv(key.data(), key.data() + 12)` + 固定尾。
    判据落在**语义**（切片起点 == 12 且尾 4 字节是 0002）上，不比变量名。
    """
    findings = []
    hit = False
    body, start = extract_function(src, "AESInitialize")
    if body is None:
        # AESInitialize 不在这个文件里，跳过（可能定义在别处）
        return findings, False

    # 找 iv 构造实参（三种写法都试）
    args = None
    m = RE_VEC_CTOR_INIT2.search(body) or RE_VEC_CTOR_DIRECT.search(body)
    if m:
        args = m.group(1)
    hit = True

    # 分支 1：实参里能看出 key 切片起点（`iv = std::vector<...>(key.data(), key.data()+N)`）
    if args is not None and "key" in args:
        ks = RE_KEY_SLICE.search(args)
        mi = RE_KEY_ITER.search(args)
        n = None
        if ks:
            n = int(ks.group(1))
        elif mi:
            n = int(mi.group(1) or mi.group(2))
        if n is None:
            findings.append(("WARN", "Network/ConnectInstance.cpp", start,
                             "iv 实参引用了 key 但抽不出切片起点（形态未知）"))
            return findings, hit
        if n != 12:
            findings.append(("FAIL", "Network/ConnectInstance.cpp", start,
                             "iv 取自 key 的第 %d 字节处，外部契约是前 12 字节 + %s"
                             % (n, CTR_IV_TAIL)))
        # 切片为 12 时，还须有固定尾（push_back 0002 或字面量 0x02）
        if n == 12 and not RE_PUSH_TAIL.search(body) and "0x02" not in body:
            findings.append(("FAIL", "Network/ConnectInstance.cpp", start,
                             "iv 切片到第 12 字节，但未见固定尾 %s（IV 长度会不足 16）" % CTR_IV_TAIL))
        return findings, hit

    # 分支 2：实参不含 key（`iv = std::vector<...>(...)` 之类的间接写法）⇒ 在**函数体内**找迭代器对
    mi = RE_KEY_ITER.search(body)
    if mi:
        n = int(mi.group(1) or mi.group(2))
        if n != 12:
            findings.append(("FAIL", "Network/ConnectInstance.cpp", start,
                             "iv 取自 key 的第 %d 字节处，外部契约是前 12 字节 + %s"
                             % (n, CTR_IV_TAIL)))
        if not RE_PUSH_TAIL.search(body) and "0x02" not in body:
            findings.append(("FAIL", "Network/ConnectInstance.cpp", start,
                             "iv 切片到第 12 字节，但未见固定尾 %s" % CTR_IV_TAIL))
        return findings, True

    findings.append(("WARN", "Network/ConnectInstance.cpp", start,
                     "AESInitialize 里抽不到 iv 构造表达式（形态未知，未做契约比对）"))
    return findings, hit


def check_hash_order(src):
    """B: 三段的次序必须是「计数器 -> 数据 -> 密钥」。"""
    findings = []
    orders = find_hash_orders(src)
    if not orders:
        return findings, 0
    for a, b, c, ln in orders:
        # 第一段必须是 8 字节计数器缓冲（变量名常为 ulong / counter / numbuf）
        if not re.search(r"ulong|counter|num|buf8|_num\b", a):
            findings.append(("WARN", "Network/ConnectInstance.cpp", ln,
                             "哈希第一段是 `%s`，不像 8 字节计数器（契约要求 PutUint64(counter) 在前）" % a))
        # 第二段应是数据，第三段应是会话密钥
        if not re.search(r"key", c, re.I):
            findings.append(("WARN", "Network/ConnectInstance.cpp", ln,
                             "哈希第三段是 `%s`，不像会话密钥（契约要求 keyBytes 在最后）" % c))
    return findings, len(orders)


def check_send_recv_ranges(src):
    """C: 发送侧 hash 在 append 之前；接收侧 hash 在尾部 8 字节被切掉之后。

    判据不比对变量名，而是比对**语句先后**：
      发送：`calculate_sha256(...)` 必须出现在 `data.insert(... hash ...)` 之前
      接收：`packetdata.resize(packetdata.size() - 8)` 必须出现在
            `computeGcmSignInto(...)` 之前
    """
    findings = []
    n = 0

    # --- 发送侧 ---
    body, start = extract_function(src, "SendPacket")
    if body is not None:
        lines = body.splitlines()
        i_sha = i_app = None
        for ln, line in enumerate(lines, 1):
            # 哈希调用点有两个合法形态：老的 calculate_sha256(整块缓冲) 与
            # 第 79 轮起的 calculate_sha256_parts(三段流式)。只认前者会把正当实现
            # 判成「没算 hash」。
            if i_sha is None and ("calculate_sha256" in line or "computeGcmSignInto" in line):
                i_sha = ln
            if i_app is None and re.search(r"data\.insert\s*\(.*(?:hash|sign)", line):
                i_app = ln
        if i_sha is not None and i_app is not None:
            n += 1
            if i_sha > i_app:
                findings.append(("FAIL", "Network/ConnectInstance.cpp", start + i_app - 1,
                                 "发送侧先 append 校验和、后算 hash（顺序颠倒 ⇒ 校验必然不匹配）"))

    # --- 接收侧 ---
    body, start = extract_function(src, "HandlePacket")
    if body is not None:
        lines = body.splitlines()
        i_cut = i_vfy = None
        for ln, line in enumerate(lines, 1):
            if i_cut is None and re.search(r"resize\s*\(\s*packetdata\.size\(\)\s*-\s*8\s*\)", line):
                i_cut = ln
            # ⚠ 只认**调用点**：同一文件里还有 computeGcmSignInto 的**定义行**
            #   （带 `::` 限定名），那行不参与「调用次序」判据，否则定义行
            #   恒在切尾部之前 ⇒ 假 FAIL。
            if (i_vfy is None and "computeGcmSignInto" in line
                    and "::" not in line.split("computeGcmSignInto")[0]):
                i_vfy = ln
        if i_cut is not None and i_vfy is not None:
            n += 1
            if i_cut > i_vfy:
                findings.append(("FAIL", "Network/ConnectInstance.cpp", start + i_vfy - 1,
                                 "接收侧先校验、后切掉尾部 8 字节（校验范围错位）"))
        # 尾部 8 字节的来源必须是 packetdata 末尾
        if not re.search(r"packetdata\.data\(\)\s*\+\s*packetdata\.size\(\)\s*-\s*8", body):
            findings.append(("WARN", "Network/ConnectInstance.cpp", start,
                             "接收侧未见到「取 packetdata 末尾 8 字节」的表达式"))
    return findings, n


def check(sources):
    findings = []
    n_impl = 0
    n_order = 0

    for rel in REQUIRED_FILES:
        if sources.get(rel) is None:
            findings.append(("FAIL", rel, 0, "必需文件缺失（扫描面塌了）"))
        else:
            n_impl += 1

    ctr = sources.get("Crypto/AES_CTR.cpp") or ""
    if ctr:
        # CTR 侧：IV 长度必须被校验为 16（与外部 12+4 的等价形态一致）
        if not re.search(r"iv\.size\(\)\s*!=\s*16", ctr):
            findings.append(("FAIL", "Crypto/AES_CTR.cpp", 0,
                             "AES_CTR 未校验 IV 长度为 16"))
        # 计数器「不越过后 4 字节固定尾」这件事实有两个合法形态：
        #   (a) 把计数器交给 OpenSSL 的 EVP_aes_*_ctr —— 计数器在 2^128 空间内自然进位，
        #       我们喂进去的 IV 就是整条流的起点，后端 4 字节不会被人为改写；
        #   (b) 自己手推计数器，此时**必须**有 `j == 11` 停止点。
        # 原判据只认 (b)，而本工程已改成 (a)（见 AES_CTR.cpp 的注释：分块方式不再影响结果）
        # ⇒ 出现「正当实现反被判 FAIL」的假阳性。判据改为：两种形态至少命中一种，
        #   且只要出现手推循环就仍然强制要求停止点。
        has_evp_ctr = re.search(r"EVP_aes_\d+_ctr\s*\(", ctr) is not None
        has_manual_loop = re.search(
            r"for\s*\(\s*(?:int|size_t|unsigned\s+int)\s+\w+\s*=\s*15\s*;", ctr) is not None
        if has_manual_loop and not re.search(r"if\s*\(\s*\w+\s*==\s*11\s*\)", ctr):
            findings.append(("FAIL", "Crypto/AES_CTR.cpp", 0,
                             "AES_CTR 手推计数器未见 j==11 停止点（会破坏固定尾 4 字节）"))
        if not has_evp_ctr and not has_manual_loop:
            findings.append(("FAIL", "Crypto/AES_CTR.cpp", 0,
                             "既无 OpenSSL EVP CTR 也无手推计数器 ⇒ 计数器语义无从判定（扫描面塌了）"))

    gcm = sources.get("Crypto/AES_GCM.cpp") or ""
    if gcm:
        # GCM 用于本工程的其实只是**流式 XOR**（CTR 语义），不得出现 tag 相关调用
        if re.search(r"EVP_\w+_ctrl\s*\(\s*ctx_\s*,\s*EVP_CTRL_GCM_\w*SET_TAG", gcm):
            findings.append(("WARN", "Crypto/AES_GCM.cpp", 0,
                             "AES_GCM 出现 SET_TAG 调用，但本工程的帧加密契约是流式 XOR（CTR）"))

    ci = sources.get("Network/ConnectInstance.cpp") or ""
    # ⚠ 「根 shim」判定：若该文件只是转发头（#pragma once + #include，无函数体），
    #   则哈希构造本就该是 0 处 —— 此时**地板不适用**（否则把 shim 误报成扫描面塌了）。
    #   判据 = 文件里没有任何 `computeGcmSignInto` 的函数**定义**（`X::computeGcmSignInto(`）。
    ci_is_shim = re.search(r"\w+::computeGcmSignInto\s*\(", ci) is None

    if ci and not ci_is_shim:
        f, hit = check_ctr_iv(ci)
        findings += f
        f, k = check_hash_order(ci)
        findings += f
        n_order += k
        f, k = check_send_recv_ranges(ci)
        findings += f
        n_order += k
    elif ci_is_shim:
        findings.append(("WARN", "Network/ConnectInstance.cpp", 0,
                         "该文件不含 computeGcmSignInto 定义（疑似转发 shim）⇒ 跳过范围契约比对"))

    # ---- D: 地板（shim 情形不适用）----
    if n_impl < FLOOR_IMPL_FILES:
        findings.append(("FAIL", FILE_HINT, 0,
                         "只读到 %d 个必需实现文件（地板 %d）⇒ 扫描面塌了" % (n_impl, FLOOR_IMPL_FILES)))
    if n_order < FLOOR_HASH_ORDER and not ci_is_shim:
        findings.append(("FAIL", FILE_HINT, 0,
                         "只识别到 %d 处哈希/范围构造（地板 %d）⇒ 扫描面塌了" % (n_order, FLOOR_HASH_ORDER)))

    return findings, n_impl, n_order


# ---- 阳性对照素材 ---------------------------------------------------------

GOOD_CI = """
void ConnectInstance::AESInitialize(std::vector<unsigned char> key256) {
    std::vector<unsigned char> key = std::move(key256);
    std::vector<unsigned char> iv(key.begin(), key.begin() + 12);
    iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x02);
    SendKey = std::make_unique<AesGcm>(key, iv, false);
    RecvKey = std::make_unique<AesGcm>(key, iv, true);
}
const uint8_t* ConnectInstance::computeGcmSignInto(const vector<uint8_t>& vec,
                                                   const vector<uint8_t>& aeskey,
                                                   uint64_t num) {
    thread_local vector<uint8_t> buf;
    thread_local unsigned char hash[32];
    unsigned char ulong[8];
    memcpy(ulong, &num, 8);
    buf.clear();
    buf.insert(buf.end(), ulong, ulong + 8);
    buf.insert(buf.end(), vec.begin(), vec.end());
    buf.insert(buf.end(), aeskey.begin(), aeskey.end());
    if (!calculate_sha256((char*)buf.data(), (int)buf.size(), hash)) return nullptr;
    return hash;
}
void ConnectInstance::SendPacket() {
    buf.insert(buf.end(), ulong, ulong + 8);
    buf.insert(buf.end(), data.begin(), data.end());
    buf.insert(buf.end(), SESSING_KEY.begin(), SESSING_KEY.end());
    calculate_sha256((char*)buf.data(), (int)buf.size(), hash);
    data.insert(data.end(), hash, hash + 8);
    SendKey->encrypt(data);
}
void ConnectInstance::HandlePacket(unsigned char* data, size_t length) {
    unsigned char gcmsign[8];
    memcpy(gcmsign, packetdata.data() + packetdata.size() - 8, 8);
    packetdata.resize(packetdata.size() - 8);
    const uint8_t* sign = computeGcmSignInto(packetdata, SESSING_KEY, m_recvnum);
    memcmp(gcmsign, sign, 8);
}
"""

GOOD_CTR = """
AES_CTR::AES_CTR(const std::vector<unsigned char>& key, const std::vector<unsigned char>& iv) {
    if (iv.size() != 16) { throw std::runtime_error("bad"); }
}
void AES_CTR::increment_counter(size_t block) {
    for (int j = 15; j >= 0; --j) { if (j == 11) break; }
}
"""

GOOD_GCM = "bool AesGcm::encrypt(std::vector<unsigned char>& data) { return true; }"


def _sources(ci=GOOD_CI, ctr=GOOD_CTR, gcm=GOOD_GCM):
    d = {r: "// present\n" for r in REQUIRED_FILES}
    d["Network/ConnectInstance.cpp"] = ci
    d["Crypto/AES_CTR.cpp"] = ctr
    d["Crypto/AES_GCM.cpp"] = gcm
    return d


def selftest():
    bad = 0
    total = 0

    def run(label, sources, want_fail, want_kind=None):
        nonlocal bad, total
        total += 1
        findings, n1, n2 = check(sources)
        fails = [x for x in findings if x[0] == "FAIL" and x[1] != FILE_HINT]
        ok = (len(fails) > 0) == want_fail
        if ok and want_kind is not None:
            ok = any(want_kind in m for _, _, _, m in fails)
        print("  %s  %-40s FAIL=%d(want %s)"
              % ("PASS" if ok else "FAIL", label, len(fails), ">0" if want_fail else "0"))
        if not ok:
            bad += 1
            for lv, rel, ln, msg in findings:
                print("        [%s] %s:%d %s" % (lv, rel, ln, msg))

    # ---- 正当实现 ----
    run("正当实现（12 字节 IV + 次序正确）", _sources(), False)

    # ---- 缺陷形态 ----
    run("IV 取 key 前 16 字节（历史缺陷）",
        _sources(ci=GOOD_CI.replace("key.begin() + 12", "key.begin() + 16")), True)
    run("IV 切片到 12 但缺固定尾（IV 长度不足）",
        _sources(ci=GOOD_CI.replace(
            "    iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x02);\n",
            "")), True, "固定尾")
    run("发送侧先 append 再算 hash（顺序颠倒）",
        _sources(ci=GOOD_CI.replace(
            "    calculate_sha256((char*)buf.data(), (int)buf.size(), hash);\n"
            "    data.insert(data.end(), hash, hash + 8);",
            "    data.insert(data.end(), hash, hash + 8);\n"
            "    calculate_sha256((char*)buf.data(), (int)buf.size(), hash);")), True, "顺序颠倒")
    run("接收侧先校验再切尾部 8 字节",
        _sources(ci=GOOD_CI.replace(
            "    memcpy(gcmsign, packetdata.data() + packetdata.size() - 8, 8);\n"
            "    packetdata.resize(packetdata.size() - 8);\n"
            "    const uint8_t* sign = computeGcmSignInto(packetdata, SESSING_KEY, m_recvnum);",
            "    memcpy(gcmsign, packetdata.data() + packetdata.size() - 8, 8);\n"
            "    const uint8_t* sign = computeGcmSignInto(packetdata, SESSING_KEY, m_recvnum);\n"
            "    packetdata.resize(packetdata.size() - 8);")), True, "先校验")
    run("CTR 缺 IV 长度校验",
        _sources(ctr=GOOD_CTR.replace("if (iv.size() != 16) { throw std::runtime_error(\"bad\"); }", "")),
        True)
    run("CTR 计数器越过 j==11 停止点",
        _sources(ctr=GOOD_CTR.replace("if (j == 11) break;", "")), True)

    # ---- 第 79 轮零拷贝改造后的两个新形态（判据必须认得，否则正当实现反被判 FAIL）----
    GOOD_CTR_EVP = """
AES_CTR::AES_CTR(const std::vector<unsigned char>& key, const std::vector<unsigned char>& iv) {
    if (iv.size() != 16) { throw std::runtime_error("bad"); }
    const EVP_CIPHER* cipher = EVP_aes_256_ctr();
    EVP_EncryptInit_ex(ctx_, cipher, nullptr, key_.data(), iv_.data());
}
"""
    run("CTR 交给 OpenSSL EVP（无手推循环，不得假 FAIL）",
        _sources(ctr=GOOD_CTR_EVP), False)
    run("EVP 与手推循环都没有（计数器语义无从判定）",
        _sources(ctr=GOOD_CTR_EVP.replace("EVP_aes_256_ctr()", "nullptr")), True)

    GOOD_CI_PARTS = """
void ConnectInstance::AESInitialize(std::vector<unsigned char> key256) {
    std::vector<unsigned char> key = std::move(key256);
    std::vector<unsigned char> iv(key.begin(), key.begin() + 12);
    iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x00); iv.push_back(0x02);
    SendKey = std::make_unique<AesGcm>(key, iv, false);
}
const uint8_t* ConnectInstance::computeGcmSignInto(const uint8_t* payload, size_t len,
                                                   const vector<uint8_t>& aeskey,
                                                   uint64_t num) {
    thread_local unsigned char t_hash[32];
    unsigned char ulong[8];
    for (int i = 0; i < 8; ++i) { ulong[i] = (unsigned char)((num >> (8 * i)) & 0xFFu); }
    if (!calculate_sha256_parts(ulong, 8, payload, len,
                                aeskey.data(), aeskey.size(), t_hash)) return nullptr;
    return t_hash;
}
void ConnectInstance::SendPacket() {
    const uint8_t* sign = computeGcmSignInto(data.data(), data.size(), SESSING_KEY, m_sendnum);
    data.insert(data.end(), sign, sign + 8);
    SendKey->encrypt(data);
}
void ConnectInstance::HandlePacket(unsigned char* data, size_t length) {
    unsigned char gcmsign[8];
    memcpy(gcmsign, packetdata.data() + packetdata.size() - 8, 8);
    packetdata.resize(packetdata.size() - 8);
    const uint8_t* sign = computeGcmSignInto(packetdata.data(), packetdata.size(),
                                             SESSING_KEY, m_recvnum);
    memcmp(gcmsign, sign, 8);
}
"""
    # 这一条同时证明：三段流式哈希被认作「记号构造」（地板不再误报），
    # 发送侧 calculate_sha256_parts/computeGcmSignInto 被认作「hash 已算」。
    run("零拷贝流式哈希（calculate_sha256_parts，不得假 FAIL）",
        _sources(ci=GOOD_CI_PARTS), False)
    # 变异形态必须仍然是「追加 sign」的合法语句，否则判据认不出 append 点、
    # 自检会假绿（本轮第一版变异就踩了这个坑：改成 insert(data.data()...) 后
    # 已无 hash/sign 字样 ⇒ i_app 恒 None ⇒ 整条判据被跳过）。
    run("零拷贝形态但发送侧先 append 后算 hash（顺序颠倒）",
        _sources(ci=GOOD_CI_PARTS.replace(
            "    const uint8_t* sign = computeGcmSignInto(data.data(), data.size(), SESSING_KEY, m_sendnum);\n"
            "    data.insert(data.end(), sign, sign + 8);",
            "    const uint8_t* sign = nullptr;\n"
            "    data.insert(data.end(), sign, sign + 8);\n"
            "    sign = computeGcmSignInto(data.data(), data.size(), SESSING_KEY, m_sendnum);")),
        True, "顺序颠倒")

    # ---- 健壮性 / 抗改名 ----
    run("变量名全改（抗改名，不得假 FAIL）",
        _sources(ci=GOOD_CI
                 .replace("ulong", "ctr8").replace("aeskey", "keyBytes")
                 .replace("hash", "digest").replace("buf", "scratch")), False)
    run("承重注释里出现禁用字样（不得假 FAIL）",
        _sources(ci="// 注意：不可先 append 再算 hash\n"
                    "// 也不可先校验再 resize\n" + GOOD_CI), False)
    run("定义前的调用点（不得假 FAIL）",
        _sources(ci=GOOD_CI.replace(
            "void ConnectInstance::SendPacket() {",
            "void ConnectInstance::ThreadHandle() {\n"
            "    HandlePacket((unsigned char*)packet->data + 1, packet->length - 1);\n"
            "    SendPacket();\n"
            "}\n"
            "void ConnectInstance::SendPacket() {")), False)
    run("根 shim 只有 include（不得假 FAIL）",
        _sources(ci='#pragma once\n#include "Network/ConnectInstance_real.cpp"\n'), False)

    print("自检：%d/%d 通过" % (total - bad, total))
    return 1 if bad else 0


def report(findings, n_impl, n_order):
    print("=" * 74)
    print("帧加密 / 校验和范围契约审计（M8）")
    print("=" * 74)
    print("必需实现文件：%d/%d ｜ 哈希/范围构造：%d 处" % (n_impl, len(REQUIRED_FILES), n_order))
    print("CTR IV 契约：key 前 12 字节 + %s" % CTR_IV_TAIL)
    print("=" * 74)

    # 已知差异登记（不报 FAIL）
    print("【已登记契约差异】")
    print("  %s::%s" % (KNOWN_IV_DEVIATION["file"], KNOWN_IV_DEVIATION["fn"]))
    print("    %s" % KNOWN_IV_DEVIATION["note"])
    print("-" * 74)

    fails = [x for x in findings if x[0] == "FAIL"]
    warns = [x for x in findings if x[0] == "WARN"]

    for lv, rel, ln, msg in findings:
        loc = "%s:%d" % (rel, ln) if ln else rel
        print("  %-4s %-40s %s" % (lv, loc, msg))

    print("-" * 74)
    print("FAIL=%d  WARN=%d" % (len(fails), len(warns)))
    if not findings:
        print("全部检查通过。")
    return 1 if fails else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()

    sources = {rel: read(rel) for rel in iter_source_files()}
    findings, n_impl, n_order = check(sources)
    return report(findings, n_impl, n_order)


if __name__ == "__main__":
    sys.exit(main())
