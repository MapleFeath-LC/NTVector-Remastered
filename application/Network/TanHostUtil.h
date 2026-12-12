#pragma once

// TanHost 系列模块共用的无状态工具：
//   · Bedrock 消息成帧（varint 长度 + 包体）与 varint 读写；
//   · GCM 8 字节签名（LE64 序号 + 数据 + 会话密钥）；
//   · 现场文件读取/JSON 解析、随机 ID、URL 编码、hex 前缀。
//
// 全部是 header-only inline：TanHost.cpp / TanHostConfig.cpp / TanHostServer.cpp /
// TanBridgeTarget.cpp 各取所需，不引入新的链接单元。

#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <json/json.h>

#include "Crypto/BinaryWriter.h"
#include "Crypto/Sha256Utils.h"

namespace tanhost {

using Clock = std::chrono::steady_clock;

// Base64 → URL-safe：'+' → '-' 、'/' → '_'。
// 原先在 TanHostConfig.cpp 与 Python/TanGame.cpp 各有一份逐行等价实现，
// 两处都是签名与房间凭证的同一步；只要一处改了字符集，
// 就会出现「签名对得上、房间进不去」这种难查的不一致。
inline std::string ToUrlSafe(std::string b64) {
    for (auto& c : b64) {
        if (c == '+')      c = '-';
        else if (c == '/') c = '_';
    }
    return b64;
}

// MC 协议变长整数（无符号 LEB128）
inline bool ReadVarUInt(const std::vector<uint8_t>& buf, size_t& pos, uint32_t* out) {
    uint32_t v = 0;
    for (int i = 0; i < 5; i++) {
        if (pos >= buf.size()) return false;
        const uint8_t b = buf[pos++];
        v |= (uint32_t)(b & 0x7F) << (7 * i);
        if ((b & 0x80) == 0) { *out = v; return true; }
    }
    return false;
}

inline void AppendVarUInt(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t tmp[10];
    const size_t n = BinaryWriter::uint_to_varint((uint64_t)v, tmp);
    out.insert(out.end(), tmp, tmp + n);
}

// content = varint(packet id) + payload；外层再套 varint(长度) —— 这就是
// MC 的「一个消息里可以塞多个包」的框架。
inline std::vector<uint8_t> McContent(uint32_t id, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> content;
    AppendVarUInt(content, id);
    content.insert(content.end(), payload.begin(), payload.end());
    return content;
}

inline std::vector<uint8_t> McMessage(const std::vector<uint8_t>& content) {
    std::vector<uint8_t> out;
    AppendVarUInt(out, (uint32_t)content.size());
    out.insert(out.end(), content.begin(), content.end());
    return out;
}

inline std::string HexPrefix(const std::vector<uint8_t>& v, size_t n) {
    std::string s;
    char buf[8];
    const size_t m = (std::min)(n, v.size());
    for (size_t i = 0; i < m; ++i) {
        std::snprintf(buf, sizeof(buf), "%02X", (unsigned)v[i]);
        s += buf;
    }
    return s;
}

// 与 ConnectInstance::computeGcmSignInto 同构（LE64 序号 + 数据 + 会话密钥）。
inline bool ComputeGcmSign(const std::vector<uint8_t>& data, const std::vector<uint8_t>& key,
                           uint64_t num, uint8_t out[8]) {
    std::string counter(8, '\0');
    for (int i = 0; i < 8; ++i) {
        counter[i] = (char)((num >> (8 * i)) & 0xFF);
    }
    unsigned char hash[32];
    if (!calculate_sha256_parts(counter.data(), counter.size(),
                                data.data(), data.size(),
                                key.data(), key.size(), hash)) {
        return false;
    }
    std::memcpy(out, hash, 8);
    return true;
}

// 读取整个文本文件；打不开/为空时返回空串。
inline std::string ReadTextFile(const char* path) {
    std::string text;
    FILE* f = std::fopen(path, "rb");
    if (!f) return text;
    char buf[4096];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    std::fclose(f);
    return text;
}

inline bool FileExists(const char* path) {
    // 控制文件每 50ms 轮询一次：用 filesystem::exists（Windows 走
    // GetFileAttributes）比 fopen/fclose 轻，避免每秒几百次打开句柄。
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

inline bool ParseJson(const std::string& s, Json::Value& out) {
    Json::CharReaderBuilder b;
    std::string err;
    std::istringstream iss(s);
    return Json::parseFromStream(b, iss, &out, &err);
}

inline bool ParseJsonText(const std::string& text, Json::Value* out) {
    Json::CharReaderBuilder builder;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    JSONCPP_STRING errs;
    return reader->parse(text.data(), text.data() + text.size(), out, &errs);
}

inline uint64_t RandomU64() {
    static thread_local std::mt19937_64 rng(
        std::random_device{}() ^
        (uint64_t)std::chrono::high_resolution_clock::now().time_since_epoch().count() ^
        (uint64_t)std::hash<std::thread::id>{}(std::this_thread::get_id()));
    return rng();
}

inline std::string RandomGuid() {
    uint64_t a = RandomU64(), b = RandomU64();
    // RFC-4122 v4 形状，仅供信令 MessageId 使用（不参与任何校验）。
    a = (a & 0xFFFFFFFFFFFF0FFFull) | 0x0000000000004000ull;
    b = (b & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;
    char buf[37];
    std::snprintf(buf, sizeof(buf),
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        (unsigned)(a >> 56) & 0xFF, (unsigned)(a >> 48) & 0xFF,
        (unsigned)(a >> 40) & 0xFF, (unsigned)(a >> 32) & 0xFF,
        (unsigned)(a >> 24) & 0xFF, (unsigned)(a >> 16) & 0xFF,
        (unsigned)(a >> 8) & 0xFF, (unsigned)a & 0xFF,
        (unsigned)(b >> 56) & 0xFF, (unsigned)(b >> 48) & 0xFF,
        (unsigned)(b >> 40) & 0xFF, (unsigned)(b >> 32) & 0xFF,
        (unsigned)(b >> 24) & 0xFF, (unsigned)(b >> 16) & 0xFF,
        (unsigned)(b >> 8) & 0xFF, (unsigned)b & 0xFF);
    return std::string(buf);
}

inline std::string UrlEncode(const std::string& s) {
    std::string out;
    char buf[8];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        }
        else {
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

} // namespace tanhost
