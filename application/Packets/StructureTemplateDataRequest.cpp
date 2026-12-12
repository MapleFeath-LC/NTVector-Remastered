#include "StructureTemplateDataRequest.h"
#include "StructureSettings.h"

uint32_t StructureTemplateDataRequest::ID() const
{
    return IDStructureTemplateDataRequest;
}

// 线格式见头文件注释。字段顺序错一个字节，服务端就整包读错位
//（错位包通常被直接断开连接，而不是报错），故此处逐字段对齐上游 Marshal。
//
// ⚠ settings 的 14 字段编码已**单点化**到 StructureSettings.h 的 WriteStructureSettings()，
//   与 StructureBlockUpdate(90) 共用同一份实现 —— 「顺序」这种东西只该定义一次。
std::vector<unsigned char> StructureTemplateDataRequest::Serializ()
{
    BinaryWriter bw(192);

    bw.WriteVarUInt32(ID());

    bw.WriteStringUTF(StructureName);
    bw.WriteUBlockPos(Vec3d{Position.x, Position.y, Position.z});

    StructureSettings s;
    s.PaletteName               = PaletteName;
    s.IgnoreEntities            = IgnoreEntities;
    s.IgnoreBlocks              = IgnoreBlocks;
    s.AllowNonTickingChunks     = AllowNonTickingChunks;
    s.Size                      = Size;
    s.Offset                    = Offset;
    s.LastEditingPlayerUniqueID = LastEditingPlayerUniqueID;
    s.Rotation                  = Rotation;
    s.Mirror                    = Mirror;
    s.AnimationMode             = AnimationMode;
    s.AnimationDuration         = AnimationDuration;
    s.Integrity                 = Integrity;
    s.Seed                      = Seed;
    s.Pivot                     = Pivot;
    WriteStructureSettings(bw, s);

    bw.WriteUInt8(RequestType);

    return bw.vect();
}
