#include "CommandRequest.h"
#include <cstring>
#include "StartupParams.h"
#include "Text.h"            // TextWireTrace / TextWireHex（共用同一份 trace 文件）

extern unsigned int MinecraftBedrockProtocolVersion;

namespace {
constexpr unsigned int ProtocolV11960 = 567;
constexpr unsigned int ProtocolV121130 = 898;   // 1.21.130：指令包 schema 换代
constexpr size_t CommandUuidSize = 16;

// 服务端实际接受的 origin.type 字符串集合。
// 目前只实测到 "player" 被接受（2557 条回执全部回显 "player"），其余名字没有成功样本。
// 不在这里断言其它名字一定非法，只是**没有证据**支持，一旦发出去就会整条连接被踢。
bool CommandOriginAcceptedByServer(const char* name)
{
    if (!name || !*name) return false;
    return std::strcmp(name, "player") == 0;
}

bool needsPlayerId(CommandOriginType originType)
{
    return originType == CommandOriginType::DevConsole || originType == CommandOriginType::Test;
}

// 36 字符 uuid 文本（8-4-4-4-12，带 '-'）-> 16 字节二进制。
// 只在长度正好 36 且第 8/13/18/23 位是 '-' 时判定为 uuid 文本，其余一律按原始字节写。
// 返回 false 表示不是 uuid 文本（或含非法十六进制字符）。
bool uuidTextToBytes(const std::string& s, unsigned char out[CommandUuidSize])
{
    if (s.size() != 36) return false;
    if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return false;
    size_t n = 0;
    int hi = -1;
    for (size_t i = 0; i < s.size(); i++) {
        const char c = s[i];
        if (c == '-') continue;
        int v;
        if (c >= '0' && c <= '9')      v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else return false;
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= CommandUuidSize) return false;
            out[n++] = (unsigned char)((hi << 4) | v);
            hi = -1;
        }
    }
    return n == CommandUuidSize;
}

// 协议 CommandOrigin.uuid 是定长 uuid（16 字节）：不足必须补零，
// 否则整包后续字段全部错位。
//
// ⚠ 36 字符的 uuid **文本**必须先解成 16 字节再写。
// 旧实现直接把字符串前 16 个字节写进去 —— 传 "bc43f325-5ac4-e9..." 时写进去的是
// 这 16 个 ASCII 字符本身，服务端读到的是乱码 uuid，且丢掉后 20 个字符。
// 实测（server_packets.log 17:00:54 那次）：
//   18 个 origin=player 的 77 都拿到 CommandOutput(79) 回执（uuid 是 16 字节二进制）；
//   唯一一个 automation_player 的 77 写的是 ASCII 文本，零回执，38ms 后 bad_packet 断线。
void writeUuid(BinaryWriter& bw, const std::string& uuid)
{
    unsigned char bin[CommandUuidSize] = {};
    if (uuidTextToBytes(uuid, bin)) {
        bw.Write(bin, CommandUuidSize);
        return;
    }

    const size_t bytesToWrite = uuid.size() < CommandUuidSize ? uuid.size() : CommandUuidSize;
    bw.Write(uuid.data(), bytesToWrite);

    if (bytesToWrite < CommandUuidSize) {
        const unsigned char zeros[CommandUuidSize] = {};
        bw.Write(zeros, CommandUuidSize - bytesToWrite);
    }
}
}

uint32_t CommandRequest::ID() const
{
    return IDCommandRequest;
}

//   command(string)
//   -> origin{ type(zigzag32), uuid(16B), request_id(string),
// ⚠⚠ 判据（推翻此前「按 minecraft-data 国际版 JSON」的口径）：
// ⚠ 与「国际版」的不对称风险：缺尾部字节 ⇒ 服务端读不到 ⇒ **必炸**；
// （完整说明见 _comment_backup 同名文件）
std::vector<unsigned char> CommandRequest::Serializ()
{
    BinaryWriter bw(command.size() + m_requestID.size() + 96);
    bw.WriteVarUInt32(ID());
    bw.WriteStringUTF(command);

    // ---- 898（1.21.130）----
    // 实测可用布局（与 NTvector-main-1030 的 CommandRequest.cpp 逐字节一致，
// （完整说明见 _comment_backup 同名文件）
    if (MinecraftBedrockProtocolVersion >= ProtocolV121130) {
        // ⚠ origin.type 在这套服务端只认 "player"。
        // 实测依据（server_packets.log 17:22:19 那次运行，uuid 已修正为 16 字节二进制）：
        //   18 个 origin="player" 的 77 全部拿到 CommandOutput(79) 回执，服务端回显 origin 名
        //   也是 "player" —— 说明字符串编码本身正确、服务端按字符串读；
        //   唯一那个 origin="automation_player" 的 77 零回执，随后 reason=90 bad_packet 断线。
        // 故这里是**值**不被接受，不是编码问题。未知名字一律退回 "player"：
        //   命令被静默拒绝是可恢复的（插件会退到 hash 对账），被踢下线不可恢复。
        const char* originName = CommandOriginName(m_commandOrigin);
        if (!originName || !CommandOriginAcceptedByServer(originName)) originName = "player";
        bw.WriteStringUTF(originName);
        writeUuid(bw, RandomUUID);
        bw.WriteStringUTF(m_requestID);
        bw.WriteInt64(m_playerID < 0 ? 0 : m_playerID);
        bw.WriteBool(m_internalSource);
        bw.WriteBool(m_unlimit);
        bw.WriteStringUTF("latest");

        std::vector<unsigned char> out = bw.vect();
        // --text-trace 时记录出站原文（与 Text 共用一份 text_wire.log）。
        if (Params::textTrace) {
            TextWireTrace("[tx cmdreq] hex=" + TextWireHex(out, 512));
        }
        return out;
    }

    //---- 860 及更早（网易变体，见上方判据）----
    // type：zigzag32（网易口径）。origin 取 0(player) 时与纯 LEB128 同字节，
    // 但 DevConsole(3) 等非零值两者不同（zigzag ⇒ 6），必须按网易写。
    bw.WriteVarInt(static_cast<int>(m_commandOrigin));
    writeUuid(bw, RandomUUID);
    bw.WriteStringUTF(m_requestID);

    if (needsPlayerId(m_commandOrigin)) {
        bw.WriteVarInt64(m_playerID);
    }

    bw.WriteBool(m_internalSource);

    if (MinecraftBedrockProtocolVersion >= ProtocolV11960) {
        // version：zigzag32（网易口径）。与 NTvector 逐字节一致。
        bw.WriteVarInt(m_commandVersion);
    }

    // m_unlimit **必须写出**：网易变体的尾字节，缺它服务端即判 bad_packet（见上方判据）。
    bw.WriteBool(m_unlimit);

    return bw.vect();
}
