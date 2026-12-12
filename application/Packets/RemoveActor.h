#pragma once
#include "PacketBase.h"

class RemoveActor : public PacketBase {
public:
    uint32_t ID() const override { return IDRemoveActor; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;
    int64_t EntityUniqueID = 0;
};
