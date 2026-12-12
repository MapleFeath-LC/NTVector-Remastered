#pragma once
#include "NBT/Tag.h"
#include "PacketBase.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

//  结构解码结果：把 133 回包里的结构 NBT 解成「能直接用」的形式
// 结构 NBT 的形态（权威：neomega `utils/structure/mc_structure/content.go`
// ⚠ 位置口径：本实现**用下标反推绝对坐标**，不采信 block_entity_data 里的 x/y/z。
// （完整说明见 _comment_backup 同名文件）
struct DecodedStructure
{
    bool        ok = false;
    std::string error;      // ok=false 时的原因（收包路径不抛异常，只记字符串）

    int32_t formatVersion = 0;
    int32_t sizeX = 0, sizeY = 0, sizeZ = 0;
    int32_t originX = 0, originY = 0, originZ = 0;

    struct PaletteEntry {
        std::string name;                            // 如 "minecraft:command_block"
        std::map<std::string, std::string> states;   // 如 {"facing_direction": "0"}（原始值，无 SNBT 后缀）

        // ★ val / version 不能丢 ★
        // 回包里每个调色板条目都带这两个字段。version 是「方块被序列化时的客户端版本号」，
        // 客户端拿它跑方块升级表：写成比实际旧的版本号（例如 1.20.10 的 18090528），
        // 1.21 才引入的状态名（minecraft:cardinal_direction 等）在旧规则下不被识别，
        // 整个调色板条目判非法，方块在导入后**直接消失**。
        // val 是旧版数字数据值，写 0 会让带 legacy data 的变体（染色玻璃等）失去身份。
        int32_t val     = 0;   // 缺省字段时保持 0（旧服务端）
        int32_t version = 0;   // 缺省字段时保持 0，由下游决定兜底
    };
    std::vector<PaletteEntry> palette;

    std::vector<int32_t> foreground;   // 长度应为 sizeX*sizeY*sizeZ
    std::vector<int32_t> background;   // 同上

    // 方块实体 NBT（只有带 block_entity_data 的位置才有条目）
    struct BlockEntity {
        int32_t    x = 0, y = 0, z = 0;
        nbt::Tag   nbt;                              // 结构化视图（保留原始类型）
        std::map<std::string, std::string> fields;   // 扁平视图，值为**原始值**（不带 SNBT 后缀/引号）

        // 取一个字段的字符串值。String 直接返回原文；数值转十进制；不存在返回空串。
        // 语义对齐 neomega 的 `tnbt["Command"].(string)`。
        std::string GetString(const std::string& key) const;
    };
    std::map<int64_t, BlockEntity> blockEntities;    // key = PackPos(x,y,z)

    static int64_t PackPos(int32_t x, int32_t y, int32_t z);
    static void    UnpackPos(int64_t key, int32_t& x, int32_t& y, int32_t& z);

    const BlockEntity* FindBlockEntity(int32_t x, int32_t y, int32_t z) const;

    // 线性下标 -> 绝对坐标。下标越界返回 false。
    bool IndexToAbsolute(int32_t index, int32_t& x, int32_t& y, int32_t& z) const;
    // 绝对坐标 -> 前景调色板下标（-1 = 区域外或空气）
    int32_t ForegroundIndexAt(int32_t x, int32_t y, int32_t z) const;
    // 该位置的方块名（区域外/空气/下标越界返回空串）
    std::string BlockNameAt(int32_t x, int32_t y, int32_t z) const;
};

// 把结构 NBT 解成 DecodedStructure。失败时 error 给出**具体**原因（缺哪个键/哪个字段类型不对），
// 而不是笼统的 "decode failed" —— 线上排障只靠这串。
bool DecodeStructureTag(const nbt::Tag& root, DecodedStructure& out);

//  StructureTemplateDataResponse(133)：结构模板数据响应（服务端 -> 客户端）
// 线格式（权威：gophertunnel / neomega 的
// ⚠ NBT 段长度不写在包里 —— 它是「除最后一个字节外的全部剩余」。
// （完整说明见 _comment_backup 同名文件）
class StructureTemplateDataResponse : public PacketBase
{
public:
    // packet.StructureTemplateResponse*
    static constexpr uint8_t kResponseExport = 1;
    static constexpr uint8_t kResponseQuery  = 2;
    static constexpr uint8_t kResponseImport = 3;

    uint32_t ID() const override;
    void Deserializ(const std::vector<unsigned char>& pack) override;
    // 零拷贝重载：直接读调用方的缓冲区（生命周期由调用方保证）。
    // 结构模板响应可到 MB 级，而原来只有 vector 版，收包线程上必须
    // 先整包 memcpy 一份。
    void Deserializ(const uint8_t* data, size_t size);

    std::string StructureName;
    bool        Success      = false;
    uint8_t     ResponseType = 0;

    std::vector<uint8_t> RawNBT;
    nbt::Tag            NBT;
    std::string         NBTRootName;
    bool                NBTParsed = false;

    // 解析/解码失败原因（Success 为真但 NBT 坏了时非空）。收包路径不抛异常。
    std::string Error;

    DecodedStructure Decoded;
};
