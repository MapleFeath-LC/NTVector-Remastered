// UpdateSubChunkBlocks(172) 线格式单测。
//
// 锁住两件事：
//   1. 字段顺序与编码（zigzag32 / 无符号 varuint32 / zigzag64 / 计数 varuint）；
//   2. **position 是世界绝对坐标**，解析时不得叠加「子区块序号 × 16」。
//      这一条是「面前放潜影盒却开到后面旧箱子」那个 bug 的回归护栏：
//      一旦有人把子区块偏移加回来，坐标会整体偏到 2 倍位置，本测试立刻失败。
//
// 参考字节在测试内**独立**用 varint/zigzag 写出（不复用 BinaryWriter 的 helper），
// 避免「被测实现和参考实现同源 ⇒ 一起错」。
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "UpdateSubChunkBlocks.h"

namespace {

int g_failed = 0;

void Check(const std::string& name, bool ok, const std::string& detail = "")
{
    if (ok) {
        std::printf("  OK   %s\n", name.c_str());
        return;
    }
    ++g_failed;
    std::printf("  FAIL %s %s\n", name.c_str(), detail.c_str());
}

// ---- 参考侧编码器（独立实现）----
void PutVarUInt(std::vector<uint8_t>& out, uint32_t value)
{
    do {
        uint8_t byte = static_cast<uint8_t>(value & 0x7F);
        value >>= 7;
        if (value) byte |= 0x80;
        out.push_back(byte);
    } while (value);
}

void PutZigZag32(std::vector<uint8_t>& out, int32_t value)
{
    PutVarUInt(out, (static_cast<uint32_t>(value) << 1) ^ static_cast<uint32_t>(value >> 31));
}

void PutZigZag64(std::vector<uint8_t>& out, int64_t value)
{
    uint64_t v = (static_cast<uint64_t>(value) << 1) ^ static_cast<uint64_t>(value >> 63);
    do {
        uint8_t byte = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        if (v) byte |= 0x80;
        out.push_back(byte);
    } while (v);
}

struct Entry {
    int32_t x;
    int32_t y;
    int32_t z;
    uint32_t runtime;
    uint32_t flags;
    int64_t entity;
    uint32_t transition;
};

void PutEntry(std::vector<uint8_t>& out, const Entry& e)
{
    PutZigZag32(out, e.x);
    PutVarUInt(out, static_cast<uint32_t>(e.y));     // y：无符号 varuint（负数按补码回绕）
    PutZigZag32(out, e.z);
    PutVarUInt(out, e.runtime);
    PutVarUInt(out, e.flags);
    PutZigZag64(out, e.entity);
    PutVarUInt(out, e.transition);
}

std::vector<uint8_t> BuildPacket(int32_t sx, int32_t sy, int32_t sz,
                                 const std::vector<Entry>& blocks,
                                 const std::vector<Entry>& extra)
{
    std::vector<uint8_t> out;
    PutZigZag32(out, sx);
    PutZigZag32(out, sy);
    PutZigZag32(out, sz);
    PutVarUInt(out, static_cast<uint32_t>(blocks.size()));
    for (size_t i = 0; i < blocks.size(); ++i) PutEntry(out, blocks[i]);
    PutVarUInt(out, static_cast<uint32_t>(extra.size()));
    for (size_t i = 0; i < extra.size(); ++i) PutEntry(out, extra[i]);
    return out;
}

} // namespace

int main()
{
    std::printf("[1] 基本字段与绝对坐标\n");
    {
        // 玩家在机器人面前 (100, 64, -7) 放下潜影盒：子区块序号 (6, 4, -1)，
        // 方块位置就是世界绝对坐标 100 / 64 / -7。
        std::vector<Entry> blocks = {
            { 100, 64, -7, 500u, 3u, 0, 1u },
            { -5, 60, 7, 1234u, 0u, -7, 0u },
        };
        std::vector<Entry> extra;
        std::vector<uint8_t> wire = BuildPacket(6, 4, -1, blocks, extra);

        UpdateSubChunkBlocks pkt;
        pkt.Deserializ(wire);
        Check("子区块序号", pkt.SubChunkX == 6 && pkt.SubChunkY == 4 && pkt.SubChunkZ == -1,
              std::to_string(pkt.SubChunkX) + "," + std::to_string(pkt.SubChunkY) + ","
                  + std::to_string(pkt.SubChunkZ));
        Check("blocks 条数", pkt.Blocks.size() == 2);
        Check("extra 为空", pkt.Extra.empty());
        if (pkt.Blocks.size() == 2) {
            const BlockUpdateEntry& a = pkt.Blocks[0];
            Check("绝对坐标不被加偏移（核心回归）",
                  a.X == 100 && a.Y == 64 && a.Z == -7,
                  std::to_string(a.X) + "," + std::to_string(a.Y) + "," + std::to_string(a.Z));
            Check("负 z 正确", a.Z == -7);
            Check("runtime_id", a.RuntimeID == 500u, std::to_string(a.RuntimeID));
            Check("flags", a.Flags == 3u);
            Check("transition_type", a.TransitionType == 1u);
            const BlockUpdateEntry& b = pkt.Blocks[1];
            Check("负 x / 负 entity", b.X == -5 && b.EntityUniqueID == -7);
            Check("runtime_id 多字节 varint", b.RuntimeID == 1234u);
        }
    }

    std::printf("[2] y 为负（1.18+ 世界高度）\n");
    {
        std::vector<Entry> blocks = { { 8, -60, 9, 42u, 0u, 0, 0u } };
        std::vector<uint8_t> wire = BuildPacket(0, -4, 0, blocks, {});
        UpdateSubChunkBlocks pkt;
        pkt.Deserializ(wire);
        Check("y=-60 按 32 位补码还原", !pkt.Blocks.empty() && pkt.Blocks[0].Y == -60,
              pkt.Blocks.empty() ? "empty" : std::to_string(pkt.Blocks[0].Y));
    }

    std::printf("[3] extra（附加层）也解析\n");
    {
        std::vector<Entry> blocks = { { 1, 2, 3, 10u, 0u, 0, 0u } };
        std::vector<Entry> extra = { { 4, 5, 6, 11u, 0u, 0, 0u } };
        std::vector<uint8_t> wire = BuildPacket(0, 0, 0, blocks, extra);
        UpdateSubChunkBlocks pkt;
        pkt.Deserializ(wire);
        Check("extra 条数", pkt.Extra.size() == 1);
        Check("extra 坐标", !pkt.Extra.empty() && pkt.Extra[0].X == 4
                  && pkt.Extra[0].Y == 5 && pkt.Extra[0].Z == 6);
    }

    std::printf("[4] 截断包不越界\n");
    {
        std::vector<uint8_t> wire = BuildPacket(1, 2, 3, { { 1, 2, 3, 4u, 0u, 0, 0u } }, {});
        for (size_t cut = 0; cut < wire.size(); ++cut) {
            std::vector<uint8_t> partial(wire.begin(), wire.begin() + cut);
            UpdateSubChunkBlocks pkt;
            pkt.Deserializ(partial);   // 只要求不崩、不读越界
        }
        Check("逐字节截断全部安全", true);
        UpdateSubChunkBlocks empty;
        empty.Deserializ({});
        Check("空包安全", empty.Blocks.empty() && empty.Extra.empty());
        Check("包号", empty.ID() == IDUpdateSubChunkBlocks);
    }

    if (g_failed) {
        std::printf("\nFAILED: %d\n", g_failed);
        return 1;
    }
    std::printf("\nALL PASS\n");
    return 0;
}
