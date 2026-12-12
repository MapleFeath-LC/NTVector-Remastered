#pragma once
#include "PacketBase.h"
class PlayerAction :
    public PacketBase
{
public:
    virtual uint32_t ID() const override
    {
        return IDPlayerAction;
    }
    // 线格式（tools/minecraft-data_1.21.120_protocol.json 的 packet_player_action）：
    //     runtime_entity_id : varint64          -> WriteVarUInt64
    //     action            : Action(zigzag32)  -> WriteVarInt
    //     position          : BlockCoordinates  -> WriteUBlockPos（x=zigzag32 / y=varint / z=zigzag32）
    //     result_position   : BlockCoordinates  -> WriteUBlockPos
    //     face              : zigzag32          -> WriteVarInt
    // ⚠ 原实现对 action / face / 三个坐标分量统统用 WriteVarUInt（纯 LEB128）。
    //   修正后线上字节**不变**的关键在于：调用方补偿了「原来靠编码错误换来的数值」——
    //   见 ClientInstance::respawn()（ActionType 0x0E->7、BlockFace 1->-1）。
    //   改动本函数前先跑 tools/packet_wire_test.sh 的 [1] 组，它会钉死该字节序列。
    virtual std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(256);
        bw.WriteVarUInt32(ID());
        bw.WriteVarUInt64(EntityRuntimeID);
        bw.WriteVarInt(ActionType);            // Action: zigzag32
        bw.WriteUBlockPos(BlockPosition);      // BlockCoordinates
        bw.WriteUBlockPos(ResultPosition);     // BlockCoordinates
        bw.WriteVarInt(BlockFace);             // face: zigzag32
        return bw.vect();
    }
    // EntityRuntimeID is the runtime ID of the player. The runtime ID is unique for each world session, and
    // entities are generally identified in packets using this runtime ID.
    uint64_t EntityRuntimeID = 0;
        // ActionType is the ID of the action that was executed by the player. It is one of the constants that may
        // be found in protocol/player.go（1.21.120 的取值表见协议 JSON 的 Action 映射：
        // 7 = respawn，14 = dimension_change_ack）。
    int ActionType = 0;
        // BlockPosition is the position of the target block, if the action with the ActionType set concerned a
        // block. If that is not the case, the block position will be zero.
    Vec3d BlockPosition = {};
        // ResultPosition is the position of the action's result. When a UseItemOn action is sent, this is the position of
        // the block clicked, but when a block is placed, this is the position at which the block will be placed.
    Vec3d ResultPosition = {};
        // BlockFace is the face of the target block that was touched. If the action with the ActionType set
        // concerned a block. If not, the face is always 0. respawn / dimension_change_ack 用 -1。
    int BlockFace = 0;
};

