#include "CommandOutput.h"
#include "CommandRequest.h"   // origin.type 名称映射（860 varint ↔ 898 字符串）
#include <cstring>  // for memcpy

extern unsigned int MinecraftBedrockProtocolVersion;

namespace {
constexpr unsigned int ProtocolV121130 = 898;

// 898：output_type 由 i8 映射改成字符串。名称取自参考实现（NTvector 898）：
// none / lastoutput / silent / alloutput / dataset。
unsigned char OutputTypeFromName(const std::string& name)
{
    if (name == "silent")     return CommandOutputTypeSilent;
    if (name == "alloutput")  return CommandOutputTypeAllOutput;
    if (name == "dataset")    return CommandOutputTypeDataSet;
    return CommandOutputTypeLastOutput;
}

const char* OutputTypeName(unsigned char v)
{
    switch (v) {
        case CommandOutputTypeSilent:   return "silent";
        case CommandOutputTypeAllOutput:return "alloutput";
        case CommandOutputTypeDataSet:  return "dataset";
        default:                        return "lastoutput";
    }
}

// 898（1.21.130）的 CommandOutput：
//   origin{ type(string), uuid(16B), request_id(string), player_entity_id(li64) }
void DeserializeV121130(const std::vector<unsigned char>& pack, CommandOutput& out)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    std::string originName;
    br.ReadStringUTF(originName);
    out.Origin.Origin = CommandOriginValueFromName(originName);

    void* uuidData = br.Read(16);
    if (uuidData) {
        memcpy(out.Origin.UUID.data(), uuidData, 16);
    }

    br.ReadStringUTF(out.Origin.RequestID);
    out.Origin.PlayerUniqueID = br.ReadInt64();   // 恒定存在，定长小端

    std::string outputTypeName;
    br.ReadStringUTF(outputTypeName);
    out.OutputType = OutputTypeFromName(outputTypeName);

    out.SuccessCount = br.ReadUInt32();           // lu32

    const uint32_t messageCount = br.ReadVarUInt();
    out.OutputMessages.clear();
    // 计数来自网络：夹到剩余字节可支撑的上限，避免畸形包触发巨额 reserve()。
    const size_t msgBound = (static_cast<size_t>(messageCount) < br.remaining())
                          ? static_cast<size_t>(messageCount) : br.remaining();
    out.OutputMessages.reserve(msgBound);

    for (size_t i = 0; i < msgBound; i++) {
        CommandOutputMessage msg;
        br.ReadStringUTF(msg.Message);   // 898：message_id 在 success 之前
        br.ReadBool(msg.Success);

        const uint32_t paramCount = br.ReadVarUInt();
        const size_t paramBound = (static_cast<size_t>(paramCount) < br.remaining())
                                ? static_cast<size_t>(paramCount) : br.remaining();
        msg.Parameters.reserve(paramBound);
        for (size_t j = 0; j < paramBound; j++) {
            std::string param;
            br.ReadStringUTF(param);
            msg.Parameters.push_back(std::move(param));
        }
        out.OutputMessages.push_back(std::move(msg));
    }

    // DataSet 是包尾可选字段：只有还有剩余字节、且首字节非 0 时才存在
    // （与参考实现一致；这里不按 OutputType 判断，避免服务端省略该字段时错位）。
    if (br.remaining() > 0 && br.ReadUInt8() != 0) {
        br.ReadStringUTF(out.DataSet);
    } else {
        out.DataSet.clear();
    }
}
}

uint32_t CommandOutput::ID() const
{
    return IDCommandOutput;
}

void CommandOutput::Deserializ(const std::vector<unsigned char>& pack)
{
    if (MinecraftBedrockProtocolVersion >= ProtocolV121130) {
        DeserializeV121130(pack, *this);
        return;
    }

    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    // 1. 读取 CommandOrigin
    // 860/网易变体：origin.type 与出站 CommandRequest 同口径 = zigzag32
    //（见 CommandRequest.cpp 的「网易口径」说明；origin=0 时与纯 LEB128 同字节，
    //  故长期未暴露）。原实现按 varuint 读，非 0 来源会解出 2×值。
    Origin.Origin = static_cast<uint32_t>(br.ReadZigZag32());

    // UUID (16 bytes, 固定长度)
    void* uuidData = br.Read(16);
    if (uuidData) {
        memcpy(Origin.UUID.data(), uuidData, 16);
    }

    // RequestID (string)
    br.ReadStringUTF(Origin.RequestID);

    // PlayerUniqueID (varint64) - 仅当 Origin == DevConsole 或 Test 时读取
    if (Origin.Origin == CommandOriginDevConsole || Origin.Origin == CommandOriginTest) {
        Origin.PlayerUniqueID = br.ReadVarInt64();
    }

    // 2. 读取 OutputType (uint8)
    OutputType = br.ReadUInt8();

    // 3. 读取 SuccessCount (varuint32)
    SuccessCount = br.ReadVarUInt();

    // 4. 读取 OutputMessages 数组
    uint32_t messageCount = br.ReadVarUInt();
    OutputMessages.clear();
    // 计数来自网络：夹到剩余字节可支撑的上限，避免畸形包触发巨额 reserve()+空转。
    const size_t msgBound = (static_cast<size_t>(messageCount) < br.remaining())
                          ? static_cast<size_t>(messageCount) : br.remaining();
    OutputMessages.reserve(msgBound);

    for (size_t i = 0; i < msgBound; i++) {
        CommandOutputMessage msg;

        // Success (bool)
        br.ReadBool(msg.Success);

        // Message (string)
        br.ReadStringUTF(msg.Message);

        // Parameters (string array)
        uint32_t paramCount = br.ReadVarUInt();
        const size_t paramBound = (static_cast<size_t>(paramCount) < br.remaining())
                                ? static_cast<size_t>(paramCount) : br.remaining();
        msg.Parameters.reserve(paramBound);
        for (size_t j = 0; j < paramBound; j++) {
            std::string param;
            br.ReadStringUTF(param);
            msg.Parameters.push_back(std::move(param));
        }

        OutputMessages.push_back(std::move(msg));
    }

    // 5. 读取 DataSet (仅当 OutputType == CommandOutputTypeDataSet 时)
    if (OutputType == CommandOutputTypeDataSet) {
        br.ReadStringUTF(DataSet);
    }
}

std::vector<unsigned char> CommandOutput::Serializ()
{
    // CommandOutput 通常由服务端下发，本工程只 Deserializ 它（见
    // CallbackManager::onIDCommandOutput）。这里同样保留下面的实现，
    // 仅用于「万一将来发送」时不产生畸形帧。
    BinaryWriter bw(256);

    // 与其他包的 Serializ 一致：先写包 ID（varuint32）。
    // 原实现从 CommandOrigin 起笔，整帧缺头部 —— 服务端会把 origin 当成
    // 包 ID 解析，直接 bad_packet。
    bw.WriteVarUInt32(ID());

    if (MinecraftBedrockProtocolVersion >= ProtocolV121130) {
        // 898：字段顺序/类型见 DeserializeV121130 上方注释（与 Deserializ 严格对称）。
        bw.WriteStringUTF(CommandOriginNameFromValue(Origin.Origin));
        bw.Write(Origin.UUID.data(), 16);
        bw.WriteStringUTF(Origin.RequestID);
        bw.WriteInt64(Origin.PlayerUniqueID);
        bw.WriteStringUTF(OutputTypeName(OutputType));
        bw.WriteUInt32(SuccessCount);
        bw.WriteVarUInt(static_cast<uint32_t>(OutputMessages.size()));
        for (const auto& msg : OutputMessages) {
            bw.WriteStringUTF(msg.Message);
            bw.WriteBool(msg.Success);
            bw.WriteVarUInt(static_cast<uint32_t>(msg.Parameters.size()));
            for (const auto& param : msg.Parameters) {
                bw.WriteStringUTF(param);
            }
        }
        const bool hasData = !DataSet.empty();
        bw.WriteBool(hasData);
        if (hasData) {
            bw.WriteStringUTF(DataSet);
        }
        return bw.vect();
    }

    // 1. 写入 CommandOrigin
    bw.WriteVarUInt(Origin.Origin);
    bw.Write(Origin.UUID.data(), 16);
    bw.WriteStringUTF(Origin.RequestID);
    if (Origin.Origin == CommandOriginDevConsole || Origin.Origin == CommandOriginTest) {
        // PlayerUniqueID 是 zigzag varint64 —— 直接用 BinaryWriter 的实现，
        // 别再手写一遍 zigzag（手写版与读侧 ReadVarInt64 必须始终配对）。
        bw.WriteVarInt64(Origin.PlayerUniqueID);
    }

    // 2. 写入 OutputType
    bw.WriteUInt8(OutputType);

    // 3. 写入 SuccessCount
    bw.WriteVarUInt(SuccessCount);

    // 4. 写入 OutputMessages
    bw.WriteVarUInt(static_cast<uint32_t>(OutputMessages.size()));
    for (const auto& msg : OutputMessages) {
        bw.WriteBool(msg.Success);
        bw.WriteStringUTF(msg.Message);
        bw.WriteVarUInt(static_cast<uint32_t>(msg.Parameters.size()));
        for (const auto& param : msg.Parameters) {
            bw.WriteStringUTF(param);
        }
    }

    // 5. 写入 DataSet
    if (OutputType == CommandOutputTypeDataSet) {
        bw.WriteStringUTF(DataSet);
    }

    return bw.vect();
}

std::vector<std::string> CommandOutput::GetAllMessages() const
{
    std::vector<std::string> result;
    result.reserve(OutputMessages.size());
    for (const auto& msg : OutputMessages) {
        result.push_back(msg.Message);
    }
    return result;
}
