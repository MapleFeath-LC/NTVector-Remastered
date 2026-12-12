#pragma once
#include "PacketBase.h"
class SetCommandsEnabled : public PacketBase {
public:
    uint32_t ID() const override { return IDSetCommandsEnabled; }
    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(2);
        bw.WriteVarUInt32(ID());
        bw.WriteBool(Enabled);
        return bw.vect();
    }
    bool Enabled = true;
};