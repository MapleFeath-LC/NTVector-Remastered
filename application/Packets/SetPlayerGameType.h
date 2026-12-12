#pragma once
#include "PacketBase.h"
class SetPlayerGameType : public PacketBase {
public:
    uint32_t ID() const override { return IDSetPlayerGameType; }
    std::vector<unsigned char> Serializ() override {
        BinaryWriter bw(2);
        bw.WriteVarUInt32(ID());
        // gamemode 协议类型 = GameMode = mapper{type: zigzag32}
        bw.WriteVarInt(GameType);
        return bw.vect();
    }
    int GameType = 0;
};