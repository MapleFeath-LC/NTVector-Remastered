#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"

// ContainerOpenPacket (0x2E) server -> client：容器窗口被打开时下发。
// 线格式（对照 minecraft-data bedrock 1.21.120）：i8 window_id（WindowID 枚举，
// 0 = 玩家背包，2+ = 各类容器）；i8 window_type（WindowType 枚举，0 = 容器，2 = 熔炉）；
// position（x zigzag32 / y varint / z zigzag32）；
// zigzag64 runtime_entity_id（实体容器：马、矿车箱等）。
struct ContainerOpenInfo {
    int8_t  WindowID = 0;
    int8_t  WindowType = 0;         // WindowType enum value
    BlockPos Position{};
    int64_t EntityUniqueID = 0;

    // 以下由 InventoryContent(49) 的 FullContainerName 填入（窗口内容到达后才知道）。
    // ItemStackRequest 的 StackRequestSlotInfo 必须用服务端下发的真实 container_id，
    // 不能按协议表硬编码 —— 网易端编号与 Bedrock 存在偏移。
    uint8_t  ContainerID = 0;              // FullContainerName.container_id
    bool     HasContainerID = false;
    bool     HasDynamicContainerID = false;
    uint32_t DynamicContainerID = 0;
};

class ContainerOpen : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDContainerOpen;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

        WindowID = br.ReadInt8();
        WindowType = br.ReadInt8();
        Position = pkt_io::ReadBlockPos(br);
        EntityUniqueID = pkt_io::ReadZigZag64(br);
    }

    ContainerOpenInfo ToInfo() const
    {
        ContainerOpenInfo info{};
        info.WindowID = WindowID;
        info.WindowType = WindowType;
        info.Position = Position;
        info.EntityUniqueID = EntityUniqueID;
        return info;
    }

    int8_t  WindowID = 0;
    int8_t  WindowType = 0;
    BlockPos Position{};
    int64_t EntityUniqueID = 0;
};
