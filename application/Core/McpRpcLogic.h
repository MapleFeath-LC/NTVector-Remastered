#pragma once
//  McpRpcLogic —— 框架级 RPC 的**纯逻辑层**（无 Python / 无网络 / 无全局参数）
//  真身：部署侧 `source/init.py` 的 `_on_rpc` 与其调用的反作弊链
//  ⚠ 所有长度/下标运算的输入都来自**不可信服务端数据**：越界一律按解析失败

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <openssl/md5.h>

#include "MsgPackCompat.h"     // 根 shim -> Core/MsgPackCompat.h
#include "RC4.h"               // 根 shim -> Crypto/RC4.h
#include "Rotor.h"             // 根 shim -> Crypto/Rotor.h
#include "ZlibCompress.h"      // 根 shim -> Crypto/ZlibCompress.h（MCPDecompress）

#if defined(_MSC_VER)
#pragma warning(disable: 4996)   // OpenSSL 3.x 的 MD5() 被标记 deprecated
#endif

namespace McpRpcLogic {

// ---------------------------------------------------------------- 基础工具

inline int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 等价 `binascii.unhexlify`，但**不抛异常**（载荷不可信）。长度非法或含非十六进制
// 字符时返回 false —— 真身此处抛 ValueError，会让整条收包链路中断。
inline bool Unhexlify(const std::string& hex, std::string& out) {
    if (hex.size() % 2 != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = HexVal(hex[i]);
        const int lo = HexVal(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back((char)((hi << 4) | lo));
    }
    return true;
}

// 等价 `binascii.hexlify(...).decode('ascii')`（**小写**十六进制）。
// 与 Easy::StringToHex(data) 的默认输出一致，但本层不引 Easy（它拖入 OpenSSL/AES）。
inline std::string Hexlify(const std::string& data) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (size_t i = 0; i < data.size(); ++i) {
        const unsigned char b = (unsigned char)data[i];
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

// 等价 Python 切片 `s[a:b]`：越界不抛、按截断处理。
inline std::string PySlice(const std::string& s, size_t a, size_t b) {
    if (a >= s.size()) return std::string();
    if (b > s.size()) b = s.size();
    if (b <= a) return std::string();
    return s.substr(a, b - a);
}

// 等价 `hashlib.md5(data).hexdigest()`（小写）。
inline std::string Md5Hex(const std::string& data) {
    unsigned char digest[16];
    MD5(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);
    return Hexlify(std::string((const char*)digest, sizeof(digest)));
}

// 取字符串型字段的字节内容（STR / BIN 都按字节用；真身对 bytes 会先 decode）。
inline std::string ValueBytes(const MpValue& v) {
    if (v.type == MpValue::STR || v.type == MpValue::BIN) return v.s;
    return std::string();
}

// ---------------------------------------------------------------- MCP 校验链

// 等价 `_mcp_init_rotor` 的密钥构造：三段常量按固定次数重复拼接（逐字复刻）。
inline const std::string& McpRotorKey() {
    static const std::string key = []() {
        const std::string dn = "j2h56ogodh3sk";
        const std::string dt = "=dziaq;";
        const std::string df = "|`o=5v7!\"-276";
        std::string tm;
        for (int i = 0; i < 4; ++i) tm += dn;
        const std::string mid = dt + dn + df;
        for (int i = 0; i < 5; ++i) tm += mid;
        tm += '$';
        tm += '@';
        for (int i = 0; i < 7; ++i) tm += dt;
        for (int i = 0; i < 2; ++i) tm += df;
        tm += '&';
        tm += ']';
        tm += '`';
        return tm;
    }();
    return key;
}

// 等价 `_mcp_reverse_data`：前 130 字节按 ^156 混淆，随后整体反转。
inline std::string McpReverseData(const std::string& data) {
    std::string buf = data;
    const size_t head = (std::min)(static_cast<size_t>(130), buf.size());
    for (size_t i = 0; i < head; ++i) {
        buf[i] = (char)((unsigned char)buf[i] ^ 156);
    }
    std::reverse(buf.begin(), buf.end());
    return buf;
}

// 等价 `_mcp_rotor_decrypt`：hex -> rotor 解密 -> zlib 解压 -> reverse。
//
// zlib 这一段走项目既有的 ZlibCompress::MCPDecompress（inflateInit 默认
// windowBits=15 ⇒ 与 Python `zlib.decompress()` 的默认 zlib 流格式一致）。
inline bool McpRotorDecrypt(const std::string& mcp_hex, std::string& out) {
    std::string packed;
    if (!Unhexlify(mcp_hex, packed)) return false;

    Rotor rotor(McpRotorKey());
    const std::string deobfuscated = rotor.decrypt(packed);

    ZlibCompress zlib;
    const std::vector<uint8_t> inflated =
        zlib.MCPDecompress(std::vector<uint8_t>(deobfuscated.begin(), deobfuscated.end()));
    if (inflated.empty()) return false;   // 解压失败（或解出空 —— 真实载荷不会为空）

    out.assign((const char*)inflated.data(), inflated.size());
    out = McpReverseData(out);
    return true;
}

// 等价 `_get_calc_check_num` 返回的闭包：calc(salt) = md5(str1 + salt + str2) 的 hexdigest。
struct CalcCheckNum {
    std::string str1;
    std::string str2;

    std::string operator()(const std::string& salt) const {
        return Md5Hex(str1 + salt + str2);
    }
};

inline bool BuildCalcCheckNum(const std::string& mcp_hex, CalcCheckNum& calc) {
    std::string mcp;
    if (!McpRotorDecrypt(mcp_hex, mcp)) return false;

    // 真身 `binascii.unhexlify("8D06E8C8B7D7B7284651AE04")`
    static const unsigned char kKey[12] = {
        0x8D, 0x06, 0xE8, 0xC8, 0xB7, 0xD7, 0xB7, 0x28, 0x46, 0x51, 0xAE, 0x04
    };
    const std::string key((const char*)kKey, sizeof(kKey));

    // 真身用 `mcp[offset]` 取长度字节（越界会抛 IndexError）；这里越界按失败返回。
    size_t offset = 141;
    if (offset >= mcp.size()) return false;
    size_t size = (unsigned char)mcp[offset] + 4;
    calc.str1 = rc4_transform(key, PySlice(mcp, offset + 4, offset + size));
    offset += size + 1;
    if (offset >= mcp.size()) return false;
    size = (unsigned char)mcp[offset] + 4;
    calc.str2 = rc4_transform(key, PySlice(mcp, offset + 4, offset + size));
    return true;
}

// ---------------------------------------------------------------- msgpack 构造

// `['ClientLoadAddonsFinishedFromGac', [], None]`
inline MpValue BuildHbAddonsFinished() {
    MpValue root = MpValue::make_array();
    root.push(MpValue::make_str("ClientLoadAddonsFinishedFromGac"));
    root.push(MpValue::make_array());
    root.push(MpValue::make_nil());
    return root;
}

// `['C2SHeartBeat', [{'is_64': False, 't': 1748429465, 'is_android': False}], None]`
// ⚠ dict 必须保插入序；`t` 是写死的固定时间戳，不是当前时间。
inline MpValue BuildHbC2S() {
    MpValue flags = MpValue::make_map();
    flags.set(MpValue::make_str("is_64"), MpValue::make_bool(false));
    flags.set(MpValue::make_str("t"), MpValue::make_int(1748429465));
    flags.set(MpValue::make_str("is_android"), MpValue::make_bool(false));

    MpValue inner = MpValue::make_array();
    inner.push(flags);

    MpValue root = MpValue::make_array();
    root.push(MpValue::make_str("C2SHeartBeat"));
    root.push(inner);
    root.push(MpValue::make_nil());
    return root;
}

// 等价 `GetStartType` 分支的编排（加解密由调用方注入）：
//   data = decrypt(unhexlify(resp[1][0]))；resp[1][0] = hexlify(encrypt(uid + data))（小写）
//   resp[0] = "SetStartType"；回包 = packb(resp)，其余字段原样重打包。
// 加解密做成注入点，是为了让编排能单独对照（identity 桩只比字段替换/顺序/hex 大小写）。
inline bool BuildSetStartType(MpValue& resp,
                              const std::string& uid_utf8,
                              const std::function<std::string(const std::string&)>& decrypt_with_tail,
                              const std::function<std::string(const std::string&)>& encrypt_with_tail,
                              std::string& out_payload) {
    if (resp.arr.size() < 2 || !resp.arr[1].is_array() || resp.arr[1].arr.empty()) return false;

    std::string raw;
    if (!Unhexlify(ValueBytes(resp.arr[1].arr[0]), raw)) return false;

    const std::string data = decrypt_with_tail(raw);
    const std::string encrypted = encrypt_with_tail(uid_utf8 + data);

    resp.arr[1].arr[0] = MpValue::make_str(Hexlify(encrypted));
    resp.arr[0] = MpValue::make_str("SetStartType");

    MpWriter w;
    w.write_value(resp);   // 其余字段按读侧 STR/BIN 原样重打包
    out_payload = w.str();
    return true;
}

// 等价 `_mcp_check_num` 的返回：`["SetMCPCheckNum", [[valM, sign] + params], None]`
//
// android_uid = uid > 2^31-1（真身 `int(setting.get_uid()) > 2147483647`）。
inline MpValue BuildSetMcpCheckNum(const std::string& mcp_hex,
                                  const std::string& salt,
                                  const std::string& player_id,
                                  const std::string& engine_version,
                                  const std::string& patch_version,
                                  bool android_uid,
                                  bool& ok) {
    ok = false;

    CalcCheckNum calc;
    if (!BuildCalcCheckNum(mcp_hex, calc)) return MpValue();

    // 真身 `if isinstance(salt, bytes): salt = salt.decode('utf-8')`
    // —— 调用方交给这里的已是同一份字节（读侧 STR/BIN 都按字节保存）。
    const std::string valM = calc(salt + "0");
    if (valM.size() < 32) return MpValue();   // md5 hexdigest 必为 32 字符

    // tmps = [ (ord(c)*2+5)^255 for c in valM ] + 平台相关尾段
    std::string joined;
    joined.reserve(valM.size() * 4 + 64);
    for (size_t i = 0; i < valM.size(); ++i) {
        const int v = ((unsigned char)valM[i] * 2 + 5) ^ 255;
        joined += std::to_string(v);
    }
    joined += engine_version;
    joined += android_uid ? "android" : "windows";
    joined += android_uid ? patch_version : engine_version;
    joined += android_uid ? "android" : "win32";
    joined += android_uid ? "2" : "0";
    joined += "12";
    joined += player_id;

    const std::string game_info = calc(joined);

    // raw = valM[16:] + ''.join(raw_params) + valM[:16]
    // raw_params = ['False', '[]', '', '', '3', game_info] ⇒ 中间两段是空串 ⇒ "False[]3"
    const std::string raw =
        PySlice(valM, 16, std::string::npos) + "False[]3" + game_info + PySlice(valM, 0, 16);
    const std::string sign = calc(raw);

    // [[valM, sign, False, [], '', '', 3, game_info]]
    MpValue row = MpValue::make_array();
    row.push(MpValue::make_str(valM));
    row.push(MpValue::make_str(sign));
    row.push(MpValue::make_bool(false));
    row.push(MpValue::make_array());
    row.push(MpValue::make_str(""));
    row.push(MpValue::make_str(""));
    row.push(MpValue::make_int(3));
    row.push(MpValue::make_str(game_info));

    MpValue rows = MpValue::make_array();
    rows.push(row);

    MpValue root = MpValue::make_array();
    root.push(MpValue::make_str("SetMCPCheckNum"));
    root.push(rows);
    root.push(MpValue::make_nil());

    ok = true;
    return root;
}

// ---------------------------------------------------------------- 分派计划

enum class RpcAction {
    NotMine,     // 未识别：调用方应把载荷交回 Python 的 on_rpc
    SendFrames,  // 识别并处理：按 frame_count 发送 frame0 / frame1
    Uid2Id,      // 识别 `c`：派发 uid2id，参数见 uid2id_arg（无回包）
    Malformed    // 识别但载荷畸形：按 frame_count 发送已构造的帧，其余跳过
};

struct RpcPlan {
    RpcAction action = RpcAction::NotMine;
    std::string frame0;
    std::string frame1;
    int frame_count = 0;
    const MpValue* uid2id_arg = nullptr;   // 指向 resp 内部（生命周期由调用方保证）
    const char* reason = "";               // Malformed 时的诊断文案
};

// 等价真身 `_on_rpc` 的分派：把「识别了什么命令、该发哪几帧、该派发什么事件」
// 全部算出来，调用方只负责执行（发包 / 触发事件 / 记日志）。
//
// uid_int 直接传入（而不是传一个 bool）：真身是在 `_mcp_check_num` **内部**做
// `int(setting.get_uid()) > 2147483647` 的平台分支判定，这个阈值属于校验链语义，
// 必须留在本层，否则 Layer 会漏掉一条协议常量。
inline RpcPlan PlanFor(MpValue& resp,
                       const std::string& uid_utf8,
                       long long uid_int,
                       const std::string& player_id,
                       const std::string& engine_version,
                       const std::string& patch_version,
                       const std::function<std::string(const std::string&)>& decrypt_with_tail,
                       const std::function<std::string(const std::string&)>& encrypt_with_tail) {
    const bool android_uid = uid_int > 2147483647LL;

    RpcPlan plan;
    if (!resp.is_array() || resp.arr.empty()) return plan;

    const std::string cmd = ValueBytes(resp.arr[0]);
    if (cmd.empty()) return plan;

    if (cmd == "S2CHeartBeat") {
        MpWriter w;
        w.write_value(BuildHbAddonsFinished());
        plan.action = RpcAction::SendFrames;
        plan.frame0 = w.str();
        plan.frame_count = 1;
        return plan;
    }

    if (cmd == "GetStartType") {
        std::string out;
        if (!BuildSetStartType(resp, uid_utf8, decrypt_with_tail, encrypt_with_tail, out)) {
            plan.action = RpcAction::Malformed;
            plan.reason = "GetStartType: malformed payload or bad hex";
            return plan;
        }
        plan.action = RpcAction::SendFrames;
        plan.frame0 = out;
        plan.frame_count = 1;
        return plan;
    }

    if (cmd == "GetMCPCheckNum") {
        // 真身顺序：**先**发 C2SHeartBeat；即便后续计算失败，这一帧也已发出。
        MpWriter w0;
        w0.write_value(BuildHbC2S());
        plan.frame0 = w0.str();
        plan.frame_count = 1;
        plan.action = RpcAction::Malformed;   // 先按「只会发出第 1 帧」记账

        if (resp.arr.size() < 2 || !resp.arr[1].is_array() || resp.arr[1].arr.size() < 2 ||
            !resp.arr[1].arr[1].is_array() || resp.arr[1].arr[1].arr.empty()) {
            plan.reason = "GetMCPCheckNum: malformed payload";
            return plan;
        }

        bool ok = false;
        const MpValue check = BuildSetMcpCheckNum(ValueBytes(resp.arr[1].arr[0]),   // mcp（hex 文本）
                                                  ValueBytes(resp.arr[1].arr[1].arr[0]),   // salt
                                                  player_id, engine_version, patch_version,
                                                  android_uid, ok);
        if (!ok) {
            plan.reason = "GetMCPCheckNum: check-num computation failed";
            return plan;
        }

        MpWriter w1;
        w1.write_value(check);
        plan.frame1 = w1.str();
        plan.frame_count = 2;
        plan.action = RpcAction::SendFrames;
        return plan;
    }

    if (cmd == "c") {
        if (resp.arr.size() >= 2 && resp.arr[1].is_array() && resp.arr[1].arr.size() >= 2) {
            plan.action = RpcAction::Uid2Id;
            plan.uid2id_arg = &resp.arr[1].arr[1];
        } else {
            plan.action = RpcAction::Malformed;
            plan.reason = "'c' command: malformed payload";
        }
        return plan;
    }

    return plan;   // NotMine
}

}  // namespace McpRpcLogic
