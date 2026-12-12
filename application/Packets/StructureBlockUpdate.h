#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"
#include "ProtocolWrite.h"
#include "StructureSettings.h"
#include <cstdint>
#include <string>
#include <vector>

// StructureBlockUpdate(90)：结构方块更新（客户端 -> 服务端）。
//
// ⚠ filtered_structure_name 是 **1.21 起才有的字段**：漏写会整包错位（服务端通常直接断开
class StructureBlockUpdate : public PacketBase
{
public:
    // packet.StructureBlockType*（gophertunnel / FFM 常量表一致）
    static constexpr int32_t kTypeData    = 0;
    static constexpr int32_t kTypeSave    = 1;
    static constexpr int32_t kTypeLoad    = 2;
    static constexpr int32_t kTypeCorner  = 3;
    static constexpr int32_t kTypeInvalid = 4;
    static constexpr int32_t kTypeExport  = 5;

    // packet.StructureRedstoneSaveMode*
    static constexpr int32_t kRedstoneSaveMemory = 0;
    static constexpr int32_t kRedstoneSaveDisk   = 1;

    uint32_t ID() const override;
    std::vector<unsigned char> Serializ() override;

    BlockPos        Position{0, 0, 0};
    std::string     StructureName;
    std::string     FilteredStructureName;
    std::string     DataField;
    bool            IncludePlayers     = false;
    bool            ShowBoundingBox    = false;
    int32_t         StructureBlockType = kTypeData;
    StructureSettings Settings;
    int32_t         RedstoneSaveMode   = kRedstoneSaveMemory;
    bool            ShouldTrigger      = false;
    bool            Waterlogged        = false;
};
