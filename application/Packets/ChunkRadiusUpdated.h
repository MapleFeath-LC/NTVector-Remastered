#pragma once
#include "PacketBase.h"
#include <string>

class ChunkRadiusUpdated : public PacketBase {
public:
    uint32_t ID() const override { return IDChunkRadiusUpdated; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;
    int32_t Radius = 0;
};
