#pragma once
#include "PacketBase.h"
class SetDifficulty : public PacketBase {
public:
    uint32_t ID() const override { return IDSetDifficulty; }
    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(4);
        bw.WriteVarUInt32(ID());
        bw.WriteVarUInt32(Difficulty);
        return bw.vect();
    }
    uint32_t Difficulty = 0;
};
