#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"
#include <cstdint>
#include <string>
#include <vector>

// StructureTemplateDataRequest(132)：结构模板数据请求（客户端 -> 服务端）。
//
// ⚠ 本工程的用途**不是**结构方块 UI，而是「读任意区域的方块 + 方块实体 NBT」：
// ⚠ 与 133 的配对约定：服务端按 structure_name **原样回填**，调用方据此做一次性配对
class StructureTemplateDataRequest : public PacketBase
{
public:
    // packet.StructureTemplateRequest*（neomega 与 FFM 的常量表一致；
    // FFM 未定义第 4 项 ImportFromSave，此处按 neomega 补全，仅作枚举完整性）
    static constexpr uint8_t kRequestExportFromSave      = 1;
    static constexpr uint8_t kRequestExportFromLoad      = 2;
    static constexpr uint8_t kRequestQuerySavedStructure = 3;
    static constexpr uint8_t kRequestImportFromSave      = 4;

    uint32_t ID() const override;
    std::vector<unsigned char> Serializ() override;

    // ---- 请求侧 ----
    std::string StructureName;
    BlockPos    Position{0, 0, 0};
    uint8_t     RequestType = kRequestExportFromSave;

    // ---- StructureSettings（14 字段，**顺序不可重排**）----
    std::string PaletteName            = "default";
    bool        IgnoreEntities         = true;
    bool        IgnoreBlocks           = false;
    bool        AllowNonTickingChunks  = false;
    BlockPos    Size{0, 0, 0};
    BlockPos    Offset{0, 0, 0};
    int64_t     LastEditingPlayerUniqueID = 0;   // 线格式为 zigzag64，非 varuint64
    uint8_t     Rotation          = 0;
    uint8_t     Mirror            = 0;
    uint8_t     AnimationMode     = 0;
    float       AnimationDuration = 0.0f;
    // 上游两处实现（neomega area_request.go / FFM simple_structure_getter.go）都传 100。
    // 协议文档写「通常为 1」，两者不冲突：Integrity 是百分比，100 == 不随机抹除。
    float       Integrity         = 100.0f;
    uint32_t    Seed              = 0;
    Vec3        Pivot{0.0f, 0.0f, 0.0f};
};
