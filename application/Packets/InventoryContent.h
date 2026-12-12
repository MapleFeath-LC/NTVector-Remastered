#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"
#include <vector>

// Simplified representation of a bedrock item stack (network format).
struct SlotItem {
    int32_t  NetworkID = 0;          // 0 = air
    uint16_t Count = 0;
    uint32_t Metadata = 0;           // plain unsigned varint
    bool     HasStackID = false;     // stack network id present
    int32_t  StackID = 0;
    int32_t  BlockRuntimeID = 0;
    std::vector<uint8_t> Extra;      // raw encapsulated "extra" payload bytes

    bool IsAir() const { return NetworkID == 0 || NetworkID == -1; }

    // 【三态物品】`IsAir()` 在本工程里有两种完全不同的含义，必须靠 StackID 区分：
    //   * 真空槽：IsAir() && (!HasStackID || StackID == 0) —— 可当空气用（放物品/切手持）。
    //   * 身份未知：IsAir() && HasStackID && StackID != 0 —— 服务端说空气但保留了 id
    //     （内容还没推下来/刚清空未同步）；此时绝不能当空气发包，否则刷空别人的手或让
    //     /enchant 打到空气上。
    // 该判定原先手写 3 次 + 反写 1 次，少写一个 StackID != 0 就会误拒合法空槽；现统一在这里。
    bool IsIdentityUnknown() const { return IsAir() && HasStackID && StackID != 0; }
    bool IsVerifiedEmpty()  const { return IsAir() && !IsIdentityUnknown(); }
};

namespace pkt_io {

    // Item（网络格式）：zigzag32 network_id（0 = air，air 后无字段）；lu16 count；
    // varint metadata；u8 has_stack_id -> zigzag32 stack_id；zigzag32 block_runtime_id；
    // varint extra 长度 + 原始 extra（nbt / can_place_on / can_destroy ...）。
    static inline void ReadItem(BinaryReader& br, SlotItem& out) {
        out = SlotItem();

        out.NetworkID = ReadZigZag32(br);
        if (out.IsAir()) {
            return;
        }

        out.Count = br.ReadUInt16();
        out.Metadata = br.ReadVarUInt();

        uint8_t hasStackId = br.ReadUInt8();
        if (hasStackId != 0) {
            out.HasStackID = true;
            out.StackID = ReadZigZag32(br);
        }

        out.BlockRuntimeID = ReadZigZag32(br);

        uint32_t extraLen = br.ReadVarUInt();
        if (extraLen > 0 && extraLen < (1 << 20)) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(br.Read(static_cast<size_t>(extraLen)));
            if (p) {
                out.Extra.assign(p, p + extraLen);
            }
        }
    }

    // Item（网络格式）序列化：与上面的 ReadItem 严格配对。
    // ⚠ 关键点：**原始 Extra 字节原样回写**，不做「解成 NBT 再重编码」。
    //   原因：extra 段 = NBT + can_place_on + can_destroy 三段的拼接，本工程只按字节
    //   缓存（SlotItem::Extra），重编码必然丢失/改写细节 ⇒ 服务端校验 held_item 时不匹配。
    //   照原字节回写可保证「读进来再写回去」逐字节等价（由对照实验钉住）。
    static inline void WriteItem(BinaryWriter& bw, const SlotItem& in) {
        bw.WriteVarInt(in.NetworkID);            // zigzag32（air 时到此为止）
        if (in.IsAir()) return;

        bw.WriteUInt16(in.Count);
        bw.WriteVarUInt32(in.Metadata);

        bw.WriteBool(in.HasStackID);
        if (in.HasStackID) {
            bw.WriteVarInt(in.StackID);
        }

        bw.WriteVarInt(in.BlockRuntimeID);

        bw.WriteVarUInt32(static_cast<uint32_t>(in.Extra.size()));
        if (!in.Extra.empty()) {
            bw.Write(in.Extra.data(), in.Extra.size());
        }
    }

}

// InventoryContentPacket (0x31) server -> client：容器/背包窗口的完整槽位表，
// 紧跟在 ContainerOpenPacket(46) 之后下发。
// 线格式：varint window_id；varint 槽位数；Item[] slots；u8 container_id；
// option dynamic_container_id；Item storage_item。
class InventoryContent : public PacketBase
{
public:
    uint32_t ID() const override
    {
        return IDInventoryContent;
    }

    void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

        WindowID = static_cast<int32_t>(br.ReadVarUInt());

        uint64_t count = br.ReadVarUInt();
        Slots.clear();
        if (count > 512) count = 512;               // sanity cap
        Slots.reserve(static_cast<size_t>(count));
        for (uint64_t i = 0; i < count; ++i) {
            SlotItem item{};
            pkt_io::ReadItem(br, item);
            Slots.push_back(std::move(item));
        }

        // FullContainerName
        ContainerID = br.ReadUInt8();
        uint8_t hasDynamic = br.ReadUInt8();
        if (hasDynamic != 0) {
            HasDynamicContainerID = true;
            DynamicContainerID = br.ReadUInt32();
        }

        // storage item (the item that owns this storage, e.g. a bundle)
        pkt_io::ReadItem(br, StorageItem);
    }

    int32_t  WindowID = 0;
    std::vector<SlotItem> Slots;

    uint8_t  ContainerID = 0;
    bool     HasDynamicContainerID = false;
    uint32_t DynamicContainerID = 0;
    SlotItem StorageItem{};
};
