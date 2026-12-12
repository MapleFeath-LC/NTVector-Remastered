// CommandRequest 线格式契约测试（字段顺序 / 编码 / 「无尾部字段」三条）。
//
// ⚠ 第 72 轮修正：本文件此前是**过时且曾长期无人运行**的版本（只被孤儿配置
//   tools/CMakeLists.txt 引用，没有对应的 *_test.sh），存在三重错误：
//     ① 调用 `packet.SetUnknownString("tail")` —— 该 setter 在 CommandRequest
//        里**根本不存在**（真实 API 是 `SetUnlimit(bool)`）；
//     ② 断言读出尾部字符串 "tail" —— 而 CommandRequest.cpp **明确不写出**
//        尾部字段（见其 Serializ() 末尾注释：1.21.120 的 packet_command_request
//        只有前面那些字段，多写一字节会让服务端读到多余尾部数据）；
//     ③ 用 zigzag 方式解码 version —— 而实现写的是 `WriteVarUInt`（纯 LEB128）。
//   即：旧断言与实现/协议都相反，任何情况下都不可能通过。
//
// ⚠⚠ 第 80 轮再次修正（2026-10-03）：口径从「minecraft-data 国际版 JSON」改为**网易变体**。
//   现场证据：桥接插件一发命令（engine.command -> CommandRequest），服务端立即回
//   Disconnect reason=90 (bad_packet)。根因 = 网易服务端期待包尾的 `unlimit` 字节，
//   而按国际版 JSON 实现不写它 ⇒ 解析时缺一个字节 ⇒ bad_packet。
//   权威对照 = NTvector-main_260927（网易适配版，命令通道在链路上真跑通）。
//
// 现按网易变体的**协议口径**重写：
//   command(string)
//   -> origin{ type(**zigzag32**), uuid(16B 定长), request_id(string),
//              [player_entity_id(zigzag64) 仅 dev_console/test] }
//   -> internal(bool)
//   -> version(**zigzag32**，协议 >= 1.19.60)
//   -> unlimit(bool)     ← 网易尾字节，缺之即 bad_packet
//
// 断言要点：type/version 用 **ReadZigZag32** 读回（若写侧退化成纯 LEB128，
// 这两个断言会立刻红 —— 5111808 的 LEB128 字节经 zigzag 解码是 2555904，不是 5111808）。
#include "Packets/CommandRequest.h"
#include "Packets/CommandOutput.h"
#include "Crypto/BinaryReader.h"
#include "Crypto/BinaryWriter.h"
#include "StartupParams.h"     // Params 的静态成员声明（下面给最小定义）

#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

unsigned int MinecraftBedrockProtocolVersion = 567;

// CommandRequest.cpp 在 --text-trace 下引用这两个诊断符号；单测不链接
// Text.cpp / StartupParams.cpp，这里给最小定义。
bool Params::textTrace = false;
void TextWireTrace(const std::string&) {}
std::string TextWireHex(const std::vector<unsigned char>&, size_t) { return std::string(); }

// ---------------------------------------------------------------------------
// 898（1.21.130）出站布局：与实测可用的参考实现（NTvector-main-1030）逐字节一致。
//   command → "player" → uuid(16B) → request_id → int64(≥0) → internal → unlimit → "latest"
// 与 860 的三处关键差异都在这里钉死：origin 是字符串、unlimit 在 version **之前**、
// version 恒为 "latest"、player_entity_id 负值必须按 0 写。
// ---------------------------------------------------------------------------
static void TestV121130Request()
{
    MinecraftBedrockProtocolVersion = 898;

    CommandRequest packet;
    packet.SetCommand("list");
    packet.SetRandomUUID("0123456789abcdef");
    packet.SetRequestID("r-1");
    packet.SetInternalSource(false);
    packet.SetUnlimit(false);      // playerID 保持默认 -1，验证「负值按 0」

    const std::vector<unsigned char> bytes = packet.Serializ();
    BinaryReader reader(const_cast<unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));

    assert(reader.ReadUInt8() == IDCommandRequest);

    std::string command;
    reader.ReadStringUTF(command);
    assert(command == "list");

    std::string origin;
    reader.ReadStringUTF(origin);
    assert(origin == "player");

    const char* uuid = static_cast<const char*>(reader.Read(16));
    assert(std::memcmp(uuid, "0123456789abcdef", 16) == 0);

    std::string requestId;
    reader.ReadStringUTF(requestId);
    assert(requestId == "r-1");

    // 写 -1 会被服务端判坏包；参考实现按 0 写。
    assert(reader.ReadInt64() == 0);

    bool internalSource = true;
    reader.ReadBool(internalSource);
    assert(internalSource == false);

    bool unlimit = true;
    reader.ReadBool(unlimit);
    assert(unlimit == false);

    std::string version;
    reader.ReadStringUTF(version);
    assert(version == "latest");

    // 恰好读完：字段顺序（尤其 unlimit 与 version）一旦错位这里立刻红。
    assert(reader.m_pointer == bytes.size());
}

// ---------------------------------------------------------------------------
// 898 入站 CommandOutput：origin/output_type 都是字符串、计数是 u32 小端、
// 消息内是 message_id + 布尔 + 参数、包尾按剩余字节决定是否读 DataSet。
// ---------------------------------------------------------------------------
static void TestV121130Output()
{
    BinaryWriter bw(64);
    bw.WriteStringUTF("player");
    const unsigned char uuid[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    bw.Write(uuid, 16);
    bw.WriteStringUTF("r-1");
    bw.WriteInt64(1234);
    bw.WriteStringUTF("lastoutput");
    bw.WriteUInt32(1);
    bw.WriteVarUInt(1);
    bw.WriteStringUTF("commands.list.success");
    bw.WriteBool(true);            // 参考实现里该布尔叫 Internal，位置与本结构体的 Success 相同
    bw.WriteVarUInt(2);
    bw.WriteStringUTF("a");
    bw.WriteStringUTF("b");
    bw.WriteUInt8(0);              // 包尾：无 DataSet

    CommandOutput output;
    output.Deserializ(bw.vect());

    assert(output.Origin.Origin == CommandOriginPlayer);
    assert(output.Origin.RequestID == "r-1");
    assert(output.Origin.PlayerUniqueID == 1234);
    assert(output.OutputType == CommandOutputTypeLastOutput);
    assert(output.SuccessCount == 1);
    assert(output.OutputMessages.size() == 1);
    assert(output.OutputMessages[0].Message == "commands.list.success");
    assert(output.OutputMessages[0].Success);
    assert(output.OutputMessages[0].Parameters.size() == 2);
    assert(output.DataSet.empty());
}

int main()
{
    CommandRequest packet;
    packet.SetCommand("say hello");
    packet.SetCommandOrigin(CommandOriginType::Player);
    packet.SetRandomUUID("0123456789abcdef");
    packet.SetRequestID("request-1");
    packet.SetInternalSource(true);
    packet.SetCommandVersion(5111808);
    packet.SetUnlimit(false);   // 仅 PythonAPI 绑定使用，不写出到线格式

    assert(packet.GetCommand() == "say hello");
    assert(packet.GetCommandOrigin() == CommandOriginType::Player);
    assert(packet.GetRandomUUID().size() == 16);

    const std::vector<unsigned char> bytes = packet.Serializ();
    BinaryReader reader(const_cast<unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
    assert(reader.ReadUInt8() == IDCommandRequest);

    std::string command;
    reader.ReadStringUTF(command);
    assert(command == "say hello");

    // origin.type：zigzag32（网易变体口径）；退化成纯 LEB128 会在非零 origin 上读到错值。
    assert(reader.ReadZigZag32() == static_cast<uint32_t>(CommandOriginType::Player));

    // uuid：定长 16 字节（写侧 writeUuid 会补零，故必须整段比对）。
    const char* uuid = static_cast<const char*>(reader.Read(16));
    assert(std::memcmp(uuid, "0123456789abcdef", 16) == 0);

    std::string requestId;
    reader.ReadStringUTF(requestId);
    assert(requestId == "request-1");

    bool internalSource = false;
    reader.ReadBool(internalSource);
    assert(internalSource);

    // version：zigzag32；协议 567 >= 1.19.60(567) 才写出。
    // 这一条同时钉死「必须是 zigzag」：若写侧退回纯 LEB128，zigzag 解码得 2555904。
    assert(reader.ReadZigZag32() == static_cast<uint32_t>(5111808));

    // 网易变体尾字节 unlimit：缺省即导致服务端 reason=90 bad_packet，必须写出。
    bool unlimit = true;
    reader.ReadBool(unlimit);
    assert(unlimit == false);

    // 整包必须被**恰好**读完：若实现少写（例如漏掉 unlimit）或多写，这里立刻暴露。
    assert(reader.m_pointer == bytes.size());

    TestV121130Request();
    TestV121130Output();

    std::cout << "CommandRequest interface test passed\n";
    return 0;
}
