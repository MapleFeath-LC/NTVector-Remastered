#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"

// UpdateBlockPacket (0x15 = 21) **server -> client**：单个方块变化。
// 线格式：BlockCoordinates{x: zigzag32, y: varint, z: zigzag32}；
//         varint block_runtime_id；varint flags；varint layer。
//
// 为什么需要它：子区块缓存（SubChunkClient::s_blockCache）只在收到 SubChunk(58) 时整块刷新，
// 而「机器人进服之后玩家才放下的箱子 / 铁砧」只会走本包 ⇒ 缓存里那个坐标永远是进服时的空气。
// 实测后果：.开箱 能找到进服前就存在的箱子，但 .界面附魔 对刚放下的铁砧报
// 「扫描不到 (7,0,3) 的方块」（TryGetCachedBlock 把「子区块已缓存但无该坐标」判为空气）。
class UpdateBlock : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDUpdateBlock;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

        X = pkt_io::ReadZigZag32(br);
        Y = static_cast<int32_t>(br.ReadVarUInt());
        Z = pkt_io::ReadZigZag32(br);
        BlockRuntimeID = static_cast<uint32_t>(br.ReadVarUInt());
        Flags = static_cast<uint32_t>(br.ReadVarUInt());
        Layer = static_cast<uint32_t>(br.ReadVarUInt());
    }

    int32_t  X = 0;
    int32_t  Y = 0;
    int32_t  Z = 0;
    uint32_t BlockRuntimeID = 0;   // 0 = 空气
    uint32_t Flags = 0;
    uint32_t Layer = 0;
};
