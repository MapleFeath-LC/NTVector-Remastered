#pragma once
#include "PacketBase.h"
#include <string>

// packet_disconnect：reason(DisconnectFailReason, zigzag32)；hide_disconnect_reason(bool)；
// hide 为 false 时其后还有 message(string) 与 filtered_message(string)。
// reason 是 varint 族而非定长 int16 —— 1 字节编码时用 ReadInt16 会把 hide 标志一起吞掉。
class Disconnect :
    public PacketBase
{
public:
    uint32_t ID() const override;
    void Deserializ(const std::vector<unsigned char>& pack) override;
    // 出站方向（客户端主动离服）—— protocol 里 disconnect(5) 是**双向**包。
    // message 为空时 Serializ() 会把 hide_disconnect_reason 置 true，
    // 客户端据此直接回服务器列表、不弹断开屏（口径取自 FFM listener.go:190）。
    std::vector<unsigned char> Serializ() override;

    int reason = 0;                    // DisconnectFailReason（已 zigzag 解码）
    bool hideDisconnectReason = false;
    std::string message;               // hide==true 时不存在，保持空串
    std::string filteredMessage;

    // reason 数值 -> 协议名；未知编号返回 "unknown(<n>)"（网易可能自定义 >121）
    static std::string reasonName(int reason);
};
