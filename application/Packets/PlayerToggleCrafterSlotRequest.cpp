#include "PlayerToggleCrafterSlotRequest.h"

uint32_t PlayerToggleCrafterSlotRequest::ID() const
{
    return IDPlayerToggleCrafterSlotRequest;
}

std::vector<unsigned char> PlayerToggleCrafterSlotRequest::Serializ()
{
    BinaryWriter bw(24);

    bw.WriteVarUInt32(ID());

    // ⚠ 定长小端 i32，不是 varint（见头文件注释）
    bw.WriteInt32(PosX);
    bw.WriteInt32(PosY);
    bw.WriteInt32(PosZ);
    bw.WriteUInt8(Slot);
    bw.WriteBool(Disabled);

    return bw.vect();
}
