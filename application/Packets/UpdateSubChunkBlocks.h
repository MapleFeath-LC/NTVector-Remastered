#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"
#include <vector>

// UpdateSubChunkBlocksPacket (0xAC = 172) **server -> client**：子区块内的批量方块变化。
//
// 为什么必须收这条：服务端给**放置者本人**发 UpdateBlock(21)，给**观察者**
// ⚠ BlockPos 编码：x = zigzag32、y = **无符号** varuint32（负数按 32 位补码回绕，
//   读出来必须转回 int32）、z = zigzag32。
// ⚠ 每条 BlockUpdate 里的 position 是**世界绝对坐标**，不是子区块内的相对偏移。
//   前面那三个子区块序号只给客户端的区块映射用，绝不能拿来加偏移
struct BlockUpdateEntry {
    int32_t  X = 0;
    int32_t  Y = 0;
    int32_t  Z = 0;
    uint32_t RuntimeID = 0;
    uint32_t Flags = 0;
    int64_t  EntityUniqueID = 0;
    uint32_t TransitionType = 0;
};

class UpdateSubChunkBlocks : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDUpdateSubChunkBlocks;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
        SubChunkX = static_cast<int32_t>(pkt_io::ReadZigZag32(br));
        SubChunkY = static_cast<int32_t>(pkt_io::ReadZigZag32(br));
        SubChunkZ = static_cast<int32_t>(pkt_io::ReadZigZag32(br));
        Blocks.clear();
        Extra.clear();
        ReadEntries(br, Blocks);
        ReadEntries(br, Extra);
    }

    int32_t SubChunkX = 0;
    int32_t SubChunkY = 0;
    int32_t SubChunkZ = 0;
    std::vector<BlockUpdateEntry> Blocks;   // 主方块层
    std::vector<BlockUpdateEntry> Extra;    // 附加层（水 / 雪等）

private:
    // 上限只是防炸内存：正常一批最多几十项；被截断时剩下的字节一律丢弃。
    static constexpr uint32_t kMaxEntries = 4096;

    static void ReadEntries(BinaryReader& br, std::vector<BlockUpdateEntry>& out)
    {
        if (br.remaining() < 1) return;
        uint32_t count = br.ReadVarUInt();
        if (count > kMaxEntries) count = kMaxEntries;
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (br.remaining() < 1) return;
            BlockUpdateEntry entry;
            entry.X = static_cast<int32_t>(pkt_io::ReadZigZag32(br));
            entry.Y = static_cast<int32_t>(br.ReadVarUInt());
            entry.Z = static_cast<int32_t>(pkt_io::ReadZigZag32(br));
            entry.RuntimeID = static_cast<uint32_t>(br.ReadVarUInt());
            entry.Flags = static_cast<uint32_t>(br.ReadVarUInt());
            entry.EntityUniqueID = br.ReadZigZag64();
            entry.TransitionType = static_cast<uint32_t>(br.ReadVarUInt());
            out.push_back(entry);
        }
    }
};
