#include "PacketViolationWarning.h"

#include "BinaryReader.h"

const char* PacketViolation::SeverityName() const noexcept
{
    switch (severity) {
    case 0: return "Warning";
    case 1: return "FinalWarning";
    case 2: return "TerminatingConnection";
    default: return "?";
    }
}

const char* PacketViolation::TypeName() const noexcept
{
    switch (type) {
    case 0: return "Malformed";
    case 1: return "OutOfBounds";
    case 2: return "BadState";
    default: return "?";
    }
}

bool PacketViolation::Parse(const uint8_t* payload, size_t size, PacketViolation& out)
{
    if (!payload || size == 0) return false;

    BinaryReader br(payload, size, BinaryReader::borrow);

    // type：varint
    uint32_t typeRaw = 0;
    if (br.ReadVarUInt32(typeRaw) == 0) return false;

    // severity：varint
    uint32_t severityRaw = 0;
    if (br.ReadVarUInt32(severityRaw) == 0) return false;

    // packet_id：zigzag32（ReadZigZag32 返回解码后的无符号值，
    // 负数场景这里不关心 —— 包 ID 不会是负的）
    if (br.remaining() == 0) return false;
    const uint32_t packetIdRaw = br.ReadZigZag32();

    // context：UTF-8 字符串（varint 长度前缀）。畸形长度由 ReadStringUTF 内部处理，
    // 读空时保持空串而不是判失败 —— 有些服务端版本不带 context。
    std::string context;
    if (br.remaining() > 0) br.ReadStringUTF(context);

    out.type = (int32_t)typeRaw;
    out.severity = (int32_t)severityRaw;
    out.packetId = (int32_t)packetIdRaw;
    out.context = std::move(context);
    return true;
}
