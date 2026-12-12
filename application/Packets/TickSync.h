#pragma once
#include "PacketBase.h"
class TickSync : public PacketBase
{
public:
    virtual uint32_t ID() const override {
        return IDTickSync;
    }
    virtual std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(25);
        // 包头是 varint。原为 WriteUInt32(ID()) —— 会写出 4 字节（17 00 00 00），
        // 而收包侧 ConnectInstance::HandlePacket 按 varint 读 id，多出的 3 个 0
        // 会被当成包体开头，使 ClientRequestTick / ServerReceptionTick 整体错位。
        bw.WriteVarUInt32(ID());
        // 线格式（packet_tick_sync）：request_time / response_time 均为 li64
        // —— 8 字节小端定长，**不是** varint。写成 varint 会让包体只有 2 字节，
        // 服务端按 li64 读越界 -> bad_packet 断线。
        bw.WriteInt64(ClientRequestTick);
        bw.WriteInt64(ServerReceptionTick);
        return bw.vect();
    }
    virtual void Deserializ(const std::vector<unsigned char>& pack) override {
        
    }
    // 必须初始化：Serializ 会无条件写出两个字段，未初始化时把栈上垃圾发给服务端。
    __int64 ClientRequestTick = 0;
    __int64 ServerReceptionTick = 0;
};

