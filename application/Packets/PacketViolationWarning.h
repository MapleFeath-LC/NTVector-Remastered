#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

// PacketViolationWarning(156)：服务端对「客户端发了非法包」的主动告警。
// 字段：type varint（0=Malformed 1=OutOfBounds 2=BadState）、severity varint
// （0=Warning 1=FinalWarning 2=TerminatingConnection）、packet_id zigzag32、
// context string（如 "Server-bound packet too large! Type=77 Size=613"）；网易变体无额外字段。
// 实测 52 字节负载：00 04 9a 01 2f "…" —— 到 context 结束正好用完。
// 宿主里显式解析它，因为它是断开之前唯一的解释（原先只剩「收到未知 156」，
// 直到 Disconnect(5) 才看到 reason=90，无从知道是哪个包）。
struct PacketViolation
{
    int32_t     type = 0;
    int32_t     severity = 0;
    int32_t     packetId = -1;
    std::string context;

    // severity / type 的语义名（认不出返回 "?"）
    const char* SeverityName() const noexcept;
    const char* TypeName() const noexcept;

    // 解析 156 的**负载**（不含包 ID 的 varint 前缀）。
    // 字段不足/越界时返回 false，out 保持原样；不抛异常（收包线程上）。
    static bool Parse(const uint8_t* payload, size_t size, PacketViolation& out);
};
