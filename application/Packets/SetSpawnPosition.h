#pragma once
#include "PacketBase.h"
class SetSpawnPosition : public PacketBase {
public:
    uint32_t ID() const override { return IDSetSpawnPosition; }
    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(32);
        bw.WriteVarUInt32(ID());
        // spawn_type / dimension 均为 zigzag32；两个位置字段是 BlockCoordinates
        //（x zigzag32、y varuint、z zigzag32），不是 3×int32 的 WriteVec3d。
        bw.WriteVarInt32(SpawnType);
        bw.WriteUBlockPos(Position);
        bw.WriteVarInt32(Dimension);
        bw.WriteUBlockPos(SpawnPosition);
        return bw.vect();
    }
    int32_t SpawnType = 0;
    Vec3d Position = {0, 0, 0};
    int32_t Dimension = 0;
    Vec3d SpawnPosition = {INT32_MIN, INT32_MIN, INT32_MIN};
};
