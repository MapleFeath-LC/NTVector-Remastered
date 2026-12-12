#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"

// ContainerClosePacket (0x2F = 47)：**双向**。
//   client -> server：主动关闭窗口。不发的话服务端会一直认为该玩家的容器还开着，
//                     之后点方块/开新容器可能被直接忽略（不断线、无回包）。
//   server -> client：服务端强制关闭窗口，例如容器方块被破坏、玩家走远。
//
// 线格式（1.21.x / protocol 819）：
//     window_id      : u8
//     container_type : u8      （与 ContainerOpen 的 window_type 同值）
//     server_side    : bool    （true 表示由服务端发起关闭）
class ContainerClose : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDContainerClose;
    }

    std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(8);
        bw.WriteVarUInt32(ID());
        bw.WriteUInt8(WindowID);
        bw.WriteUInt8(ContainerType);
        bw.WriteBool(ServerSide);
        return bw.vect();
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
        // WindowID / WindowType 协议类型均为 i8（ContainerOpen 同源，也按 i8 读）。
        // 原来用 u8 读：≥128 的窗口号（负值窗口，如 -100 drop_contents）会解成 200，
        // 与 ContainerOpen 存入的负键失配。
        WindowID = br.ReadInt8();
        ContainerType = br.ReadInt8();
        bool server = false;
        br.ReadBool(server);
        ServerSide = server;
    }

    int8_t  WindowID = 0;
    int8_t  ContainerType = 0;
    bool    ServerSide = false;
};
