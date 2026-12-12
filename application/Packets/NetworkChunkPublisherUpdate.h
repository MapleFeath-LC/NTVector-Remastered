#pragma once
#include "PacketBase.h"
class NetworkChunkPublisherUpdate : public PacketBase {
public:
    uint32_t ID() const override { return IDNetworkChunkPublisherUpdate; }
    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(20);
        bw.WriteVarUInt32(ID());
        // coordinates = BlockCoordinates（x zigzag32、y varuint、z zigzag32）
        bw.WriteVarInt(Position.x);
        bw.WriteVarUInt(static_cast<unsigned int>(Position.y));
        bw.WriteVarInt(Position.z);
        // radius = varint（无符号）
        bw.WriteVarUInt(static_cast<unsigned int>(Radius));
        // saved_chunks：array{countType: lu32, type: {x zigzag32, z zigzag32}}
        // 原实现完全缺失该尾部字段，服务端读到这里会认为包被截断。
        bw.WriteVarUInt(static_cast<unsigned int>(SavedChunks.size()));
        for (const auto& chunk : SavedChunks) {
            bw.WriteVarInt(chunk.first);
            bw.WriteVarInt(chunk.second);
        }
        return bw.vect();
    }
    Vec3d Position = {};
    int32_t Radius = 0;
    std::vector<std::pair<int32_t, int32_t>> SavedChunks;
};