#include "StructureBlockUpdate.h"

uint32_t StructureBlockUpdate::ID() const
{
    return IDStructureBlockUpdate;
}

std::vector<unsigned char> StructureBlockUpdate::Serializ()
{
    BinaryWriter bw(256);

    bw.WriteVarUInt32(ID());

    bw.WriteUBlockPos(Vec3d{Position.x, Position.y, Position.z});
    bw.WriteStringUTF(StructureName);
    bw.WriteStringUTF(FilteredStructureName);   // ⚠ 1.21 起必需，漏写整包错位
    bw.WriteStringUTF(DataField);
    bw.WriteBool(IncludePlayers);
    bw.WriteBool(ShowBoundingBox);
    bw.WriteVarInt32(StructureBlockType);       // zigzag32
    WriteStructureSettings(bw, Settings);
    bw.WriteVarInt32(RedstoneSaveMode);         // zigzag32
    bw.WriteBool(ShouldTrigger);
    bw.WriteBool(Waterlogged);

    return bw.vect();
}
