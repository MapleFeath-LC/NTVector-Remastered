#include "Network/TanHostControl.h"

#include "Crypto/Base64Cpp.h"
#include "Network/TanHostRuntime.h"
#include "Network/TanHostServer.h"
#include "Network/TanHostUtil.h"

#include <json/json.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace tanhost {

namespace {

// 读取控制文件并立即删除（一次性消费；先删再解析可避免同一指令执行两次）。
std::string ConsumeFile(const char* name) {
    std::string text = ReadTextFile(name);
    std::remove(name);
    return text;
}

// 控制文件允许带 BOM/换行/前缀说明，从第一个 '{' 开始解析。
bool ParseControlJson(const std::string& spec, Json::Value* root) {
    const size_t brace = spec.find("{");
    if (brace == std::string::npos) return false;
    return ParseJson(spec.substr(brace), *root) && root->isObject();
}

std::string Trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \r\n\t");
    if (b == std::string::npos) return std::string();
    const size_t e = s.find_last_not_of(" \r\n\t");
    return s.substr(b, e - b + 1);
}

// "0x1A 2b,3C" / "1a2b3c" -> 字节；非法字符返回空。
std::vector<uint8_t> ParseHex(const std::string& text) {
    std::vector<uint8_t> out;
    std::string digits;
    digits.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '0' && i + 1 < text.size() && (text[i + 1] == 'x' || text[i + 1] == 'X')) {
            ++i;   // 跳过 0x
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == '-') continue;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return {};
        }
        digits.push_back(c);
    }
    if (digits.size() % 2 != 0) return {};
    out.reserve(digits.size() / 2);
    for (size_t i = 0; i + 1 < digits.size(); i += 2) {
        auto nibble = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
            if (c >= 'a' && c <= 'f') return (uint8_t)(c - 'a' + 10);
            return (uint8_t)(c - 'A' + 10);
        };
        out.push_back((uint8_t)((nibble(digits[i]) << 4) | nibble(digits[i + 1])));
    }
    return out;
}

// 「nid」缺省/空/"*" 都视为全体。
const char* DescribeTarget(const std::string& nid) {
    return (nid.empty() || nid == "*") ? "全体玩家" : "指定玩家";
}

void RunTransfer(HostServer& server, const std::string& spec) {
    const size_t brace = spec.find("{");
    if (brace != std::string::npos) {
        Json::Value root;
        if (ParseControlJson(spec, &root)) {
            const std::string nid = root["nid"].asString();
            const std::string host = root["host"].asString();
            const int port = root["port"].asInt();
            if (!nid.empty()) server.TransferOneByNid(nid, host, port);
        }
        return;
    }
    // 旧格式：空内容或 "host:port" = 全体。
    std::string host;
    int port = 0;
    const size_t colon = spec.rfind(':');
    if (colon != std::string::npos) {
        host = Trim(spec.substr(0, colon));
        port = std::atoi(spec.c_str() + colon + 1);
    }
    server.TransferAllNow(host, port);
}

void RunDisconnect(HostServer& server, const std::string& spec, bool all) {
    Json::Value root;
    std::string nid = all ? std::string("*") : std::string();
    int reason = 55;
    std::string message = "你已被房主断开连接";
    if (ParseControlJson(spec, &root)) {
        if (!all && root["nid"].isString()) nid = root["nid"].asString();
        if (root["reason"].isInt() || root["reason"].isUInt()) {
            reason = (int)root["reason"].asInt64();
        }
        if (root["message"].isString()) message = root["message"].asString();
    }
    else if (!all) {
        nid = Trim(spec);   // 纯文本 NID
    }
    if (nid.empty()) {
        HostPrint("断开指令缺少 NID");
        return;
    }
    HostPrint(std::string("手动断开（") + DescribeTarget(nid) + "）");
    server.DisconnectPlayers(nid, reason, message);
}

// 解析发包指令：{"nid","packet_id","payload_b64"/"payload_hex"}。
bool ParseSendSpec(const std::string& spec, std::string* nid, uint32_t* packet_id,
                   std::vector<uint8_t>* payload) {
    Json::Value root;
    if (!ParseControlJson(spec, &root)) {
        HostPrint("发包指令不是合法 JSON");
        return false;
    }
    const long long pid = root["packet_id"].asInt64();
    if (pid <= 0) {
        HostPrint("发包指令缺少 packet_id");
        return false;
    }
    *nid = root["nid"].asString();
    *packet_id = (uint32_t)pid;
    payload->clear();
    const std::string b64 = root["payload_b64"].asString();
    const std::string hex = root["payload_hex"].asString();
    if (!b64.empty()) {
        const std::string raw = Base64Cpp::base64_decode(b64);
        payload->assign(raw.begin(), raw.end());
    }
    else if (!hex.empty()) {
        *payload = ParseHex(hex);
        if (payload->empty() && !Trim(hex).empty()) {
            HostPrint("发包指令的 payload_hex 非法");
            return false;
        }
    }
    return true;
}

void RunSend(HostServer& server, const std::string& spec) {
    std::string nid;
    uint32_t packet_id = 0;
    std::vector<uint8_t> payload;
    if (!ParseSendSpec(spec, &nid, &packet_id, &payload)) return;
    const size_t sent = server.SendPacketToPlayers(nid, packet_id, payload);
    HostPrint("发包到玩家 id=" + std::to_string(packet_id)
              + " -> " + DescribeTarget(nid)
              + "，成功 " + std::to_string(sent) + " 人");
}

void RunTargetSend(HostServer& server, const std::string& spec) {
    std::string nid;
    uint32_t packet_id = 0;
    std::vector<uint8_t> payload;
    if (!ParseSendSpec(spec, &nid, &packet_id, &payload)) return;
    const size_t sent = server.SendPacketToTargets(nid, packet_id, payload);
    HostPrint("向目标服务器发包 id=" + std::to_string(packet_id)
              + " -> " + DescribeTarget(nid)
              + "，成功 " + std::to_string(sent) + " 人");
}

void RunTargetDisconnect(HostServer& server, const std::string& spec) {
    Json::Value root;
    std::string nid;
    std::string message;
    if (ParseControlJson(spec, &root)) {
        nid = root["nid"].asString();
        if (root["message"].isString()) message = root["message"].asString();
    }
    else {
        nid = Trim(spec);
    }
    if (nid.empty()) nid = "*";
    server.DisconnectTargets(nid, message);
}

void RunTargetReconnect(HostServer& server, const std::string& spec) {
    Json::Value root;
    std::string nid;
    std::string host;
    int port = 0;
    if (ParseControlJson(spec, &root)) {
        nid = root["nid"].asString();
        host = root["host"].asString();
        port = root["port"].asInt();
    }
    else {
        nid = Trim(spec);
    }
    if (nid.empty()) nid = "*";
    server.ReconnectTargets(nid, host, port);
}

void RunText(HostServer& server, const std::string& spec) {
    Json::Value root;
    std::string nid = "*";
    std::string message = Trim(spec);
    if (ParseControlJson(spec, &root)) {
        if (root["nid"].isString()) nid = root["nid"].asString();
        message = root["message"].asString();
    }
    if (message.empty()) {
        HostPrint("聊天指令内容为空");
        return;
    }
    const size_t sent = server.SendTextToPlayers(nid, message);
    HostPrint("已发送聊天消息 -> " + std::string(DescribeTarget(nid))
              + "，成功 " + std::to_string(sent) + " 人");
}

void RunBroadcast(HostServer& server, const std::string& spec) {
    Json::Value root;
    std::string message = Trim(spec);
    if (ParseControlJson(spec, &root)) message = root["message"].asString();
    if (message.empty()) {
        HostPrint("全体消息内容为空");
        return;
    }
    const size_t sent = server.SendTextToPlayers("*", message);
    HostPrint("已向全体玩家发送消息，成功 " + std::to_string(sent) + " 人");
}

// 桥接进入节奏：{"seconds":N} 或纯数字；开始转发 StartGame 之后的数据包前先等 N 秒。
void RunForwardDelay(HostServer& server, const std::string& spec) {
    int seconds = 0;
    Json::Value root;
    if (ParseControlJson(spec, &root)) {
        if (root["seconds"].isInt() || root["seconds"].isUInt()) {
            seconds = (int)root["seconds"].asInt64();
        }
    }
    else {
        seconds = std::atoi(Trim(spec).c_str());
    }
    server.SetForwardDelaySeconds(seconds);
}

// 手动开始转发：把挂起的后续数据立即放给客人。
void RunStartForward(HostServer& server, const std::string& spec) {
    Json::Value root;
    std::string nid;
    if (ParseControlJson(spec, &root)) nid = root["nid"].asString();
    else nid = Trim(spec);
    if (nid.empty()) nid = "*";
    server.OpenForward(nid);
}

// 进入节奏模式：auto（N 秒后自动转发）/ manual（等手动开始转发）/ immediate。
void RunForwardMode(HostServer& server, const std::string& spec) {
    Json::Value root;
    std::string mode = Trim(spec);
    int seconds = -1;
    if (ParseControlJson(spec, &root)) {
        mode = root["mode"].asString();
        if (root["seconds"].isInt() || root["seconds"].isUInt()) {
            seconds = (int)root["seconds"].asInt64();
        }
    }
    if (mode == "manual") {
        server.SetManualForward(true);
    }
    else if (mode == "immediate") {
        server.SetManualForward(false);
        server.SetForwardDelaySeconds(0);
    }
    else {
        server.SetManualForward(false);
        if (seconds >= 0) server.SetForwardDelaySeconds(seconds);
    }
}

} // namespace

bool PollHostControls(HostServer& server, HostControlState* state) {
    if (!state) return false;

    if (FileExists("tan_host.stop")) {
        ConsumeFile("tan_host.stop");
        HostPrint("收到停止请求，正在关闭房间...");
        state->stop_requested = true;
    }

    // 「主动转服」开关：文件存在 = 开。
    {
        const bool on = FileExists("tan_host.auto_transfer");
        if (on != state->auto_transfer_on) {
            state->auto_transfer_on = on;
            server.SetAutoTransfer(on);
            HostPrint(on ? "已开启主动转服：玩家发出数据包后自动转服"
                         : "已关闭主动转服：可在「转服配置」里单独转服");
        }
    }

    if (FileExists("tan_host.transfer")) {
        RunTransfer(server, ConsumeFile("tan_host.transfer"));
    }

    if (FileExists("tan_host.kick")) {
        const std::string spec = ConsumeFile("tan_host.kick");
        std::string nid;
        Json::Value root;
        if (ParseControlJson(spec, &root)) nid = root["nid"].asString();
        else nid = Trim(spec);
        if (!nid.empty()) {
            server.DisconnectPlayers(nid, 55, "你已被 Server 踢出房间");
        }
    }

    if (FileExists("tan_host.disconnect")) {
        RunDisconnect(server, ConsumeFile("tan_host.disconnect"), false);
    }

    if (FileExists("tan_host.disconnect_all")) {
        RunDisconnect(server, ConsumeFile("tan_host.disconnect_all"), true);
    }

    if (FileExists("tan_host.send")) {
        RunSend(server, ConsumeFile("tan_host.send"));
    }

    if (FileExists("tan_host.text")) {
        RunText(server, ConsumeFile("tan_host.text"));
    }

    if (FileExists("tan_host.broadcast")) {
        RunBroadcast(server, ConsumeFile("tan_host.broadcast"));
    }

    if (FileExists("tan_host.forward_delay")) {
        RunForwardDelay(server, ConsumeFile("tan_host.forward_delay"));
    }
    // 兼容旧名：含义已改为「进入世界后延迟转发」，不再是本地假世界。
    if (FileExists("tan_host.fake_world")) {
        RunForwardDelay(server, ConsumeFile("tan_host.fake_world"));
    }
    if (FileExists("tan_host.forward_mode")) {
        RunForwardMode(server, ConsumeFile("tan_host.forward_mode"));
    }
    if (FileExists("tan_host.start_forward")) {
        RunStartForward(server, ConsumeFile("tan_host.start_forward"));
    }

    // 桥接模式：玩家 <-> 目标服务器连接控制。
    if (FileExists("tan_host.target_disconnect")) {
        RunTargetDisconnect(server, ConsumeFile("tan_host.target_disconnect"));
    }
    if (FileExists("tan_host.target_reconnect")) {
        RunTargetReconnect(server, ConsumeFile("tan_host.target_reconnect"));
    }
    if (FileExists("tan_host.target_send")) {
        RunTargetSend(server, ConsumeFile("tan_host.target_send"));
    }

    return state->stop_requested;
}

} // namespace tanhost
