#pragma once
#include "NBT/Tag.h"
#include "PacketBase.h"
#include "ProtocolRead.h"
#include <map>
#include <string>
#include <vector>

// BlockActorDataPacket (0x38) 双向：方块实体 NBT（告示牌/命令方块/容器名）变更时下发，
// 玩家编辑告示牌时也由客户端上报。
// 线格式：position（x zigzag32 / y varint / z zigzag32）+ NBT（占满剩余）。
class BlockActorData : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDBlockActorData;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override;

    // 客户端 -> 服务端：把 NBT 写回方块实体（M48 的主写路径）。
    //
    // ⚠ 根名必须为空：gophertunnel 的 nbt.Encoder.Encode 走 `marshal(val, "")`
    // ⚠ 这也解释了收包侧 FlattenNbt 为何把「非空根名」额外暴露成 out["id"]：那是兼容
    std::vector<unsigned char> Serializ() override;

    // 与 Serializ() 同物，但把「NBT 编码失败」暴露成返回值 + 错误串。
    // Serializ() 自身无法返回错误（基类签名固定），失败时只发「根 END」包并把原因
    // 留在 SerializeError —— 发包方要用 NeoWriteBlockActorNbt 之类**必须先看返回值**，
    // 否则「NBT 没写进去」会被静默当成「写成功」。
    bool TrySerialize(std::vector<unsigned char>& out, std::string& error);

    // 便捷构造：直接给结构化 NBT（根名固定为空，见上）。
    void SetNBT(nbt::Tag root) { NBT = std::move(root); NBTRootName.clear(); }

    // Flatten a binary NBT named tag into a flat map (dotted keys for nested
    // compounds, e.g. "frontText.Text"). Returns false if the payload is not
    // valid NBT.
    static bool FlattenNbt(const uint8_t* data, size_t len, std::map<std::string, std::string>& out);

    BlockPos Position{};
    std::vector<uint8_t> RawNBT;
    std::map<std::string, std::string> NBTFields;

    // 结构化 NBT 视图（新版新增能力）：
    //   NBTFields 仍由本文件内的有界游标解析器（NbtCursor）产出，收包侧遇畸形/截断
    //   数据只截断不越界；NBT / NBTRootName 则给出完整的 nbt::Tag 解析结果，供
    //   PythonAPI/StructuredProtocol.cpp 转换成 Python 对象使用。
    nbt::Tag NBT;
    std::string NBTRootName;
    std::string NBTError;
    bool NBTParsed = false;

    // 发送侧：TrySerialize 失败时的原因（收包侧的原因在 NBTError）。
    std::string SerializeError;
};
