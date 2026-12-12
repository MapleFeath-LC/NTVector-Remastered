// SetActorData(39) 编解码对照实验驱动。
//
// 覆盖：
//   T1 手工构造线格式 -> Deserializ：四种标量类型 + 旗标位 + 属性 + tick
//   T2 Serializ -> Deserializ 环回：字段逐项相等（含 CompoundTag 原始切片）
//   T3 畸形包必须**失败**：超大 count / 未知类型 / 截断
//   T4 ActorDataStore 按键累计（本包是增量下发，整包替换会丢旗标）
//   T5 SetCompound 编码 -> 环回可读
//
// 退出码：0 = 全过；1 = 有 [FAIL]。
#include "ActorDataStore.h"
#include "SetActorData.h"
#include <cstdio>
#include <string>
#include <vector>

static int g_ok = 0;
static int g_fail = 0;

static void check(bool cond, const char* name) {
    if (cond) { std::printf("[ OK ] %s\n", name); ++g_ok; }
    else { std::printf("[FAIL] %s\n", name); ++g_fail; }
}

// 去掉 Serializ 写入的包头 varint（ID），还原成收包侧看到的载荷。
static std::vector<unsigned char> stripHeader(const std::vector<unsigned char>& raw) {
    BinaryReader br(raw.data(), raw.size(), BinaryReader::borrow);
    uint32_t id = 0;
    const uint32_t len = br.ReadVarUInt32(id);
    std::vector<unsigned char> out;
    if (len == 0 || len >= raw.size()) return out;
    out.assign(raw.begin() + len, raw.end());
    return out;
}

// 一条复合标签的原始字节（NBT 网络小端）：
// root 类型字节(TAG_Compound) + 根名（空串）+ 内容 abc=7(int) + TAG_End。
// 形态与 neomega reader.go:279-287 的 NBT()（Decode 自己读 root 头）一致。
static std::vector<uint8_t> sampleCompound() {
    std::vector<uint8_t> c;
    c.push_back(10);                      // root: TAG_Compound
    c.push_back(0);                       // 根名长度 0（空串）
    c.push_back(3);                       // TAG_INT
    c.push_back(3); c.push_back('a'); c.push_back('b'); c.push_back('c');   // 名称长度前缀 + 名称
    c.push_back(0x0e);                    // zigzag32(7) = 14
    c.push_back(0x00);                    // TAG_End
    return c;
}

static std::vector<unsigned char> buildSample() {
    BinaryWriter bw(128);
    bw.WriteVarUInt64(12345);                                  // EntityRuntimeID
    bw.WriteVarUInt32(5);                                      // metadata count

    bw.WriteVarUInt32(EntityDataKeyFlags);                     // 0: flags(int64)
    bw.WriteVarUInt32(EntityDataTypeInt64);
    bw.WriteVarInt64((int64_t)1 << EntityDataFlagSneaking);

    bw.WriteVarUInt32(EntityDataKeyName);                      // 4: name(string)
    bw.WriteVarUInt32(EntityDataTypeString);
    bw.WriteStringUTF("Steve");

    bw.WriteVarUInt32(EntityDataKeyAirSupply);                 // 7: air(int16)
    bw.WriteVarUInt32(EntityDataTypeInt16);
    bw.WriteUInt16(300);

    bw.WriteVarUInt32(EntityDataKeyScale);                     // 38: scale(float)
    bw.WriteVarUInt32(EntityDataTypeFloat32);
    bw.WriteFloat(1.5f);

    bw.WriteVarUInt32(EntityDataKeyNPCData);                   // 40: nbt(compound)
    bw.WriteVarUInt32(EntityDataTypeCompoundTag);
    const std::vector<uint8_t> c = sampleCompound();
    bw.Write(c.data(), c.size());

    bw.WriteVarUInt32(1);                                      // integer properties
    bw.WriteVarUInt32(7);
    bw.WriteVarInt32(-42);
    bw.WriteVarUInt32(1);                                      // float properties
    bw.WriteVarUInt32(9);
    bw.WriteFloat(2.5f);

    bw.WriteVarUInt64(999);                                    // tick
    return bw.vect();
}

int main() {
    // ---- T1 收包解析 ----
    {
        SetActorData pkt;
        pkt.Deserializ(buildSample());
        check(pkt.Parsed, "T1.1 正常包解析成功");
        check(pkt.EntityRuntimeID == 12345u, "T1.2 runtime id");
        check(pkt.Tick == 999u, "T1.3 tick");
        check(pkt.Flag(EntityDataKeyFlags, EntityDataFlagSneaking), "T1.4 潜行旗标置位");
        check(!pkt.Flag(EntityDataKeyFlags, EntityDataFlagOnFire), "T1.5 着火旗标未置位");
        const ActorDataValue* name = pkt.Find(EntityDataKeyName);
        check(name && name->s == "Steve", "T1.6 字符串元数据");
        const ActorDataValue* air = pkt.Find(EntityDataKeyAirSupply);
        check(air && air->i == 300, "T1.7 int16 元数据");
        const ActorDataValue* scale = pkt.Find(EntityDataKeyScale);
        check(scale && scale->f == 1.5f, "T1.8 float 元数据");
        const ActorDataValue* nbt = pkt.Find(EntityDataKeyNPCData);
        check(nbt && nbt->type == EntityDataTypeCompoundTag, "T1.9 compound 类型");
        check(nbt && nbt->raw == sampleCompound(), "T1.10 compound 原始切片");
        check(nbt && nbt->nbt.isObject() && nbt->nbt["abc"].asInt() == 7, "T1.11 compound 内容");
        check(pkt.Properties.integers.size() == 1 && pkt.Properties.integers[0].index == 7 &&
                  pkt.Properties.integers[0].value == -42, "T1.12 整型属性（zigzag）");
        check(pkt.Properties.floats.size() == 1 && pkt.Properties.floats[0].index == 9 &&
                  pkt.Properties.floats[0].value == 2.5f, "T1.13 浮点属性");
    }

    // ---- T2 环回 ----
    {
        SetActorData src;
        src.Deserializ(buildSample());
        const std::vector<unsigned char> wire = stripHeader(src.Serializ());
        SetActorData dst;
        dst.Deserializ(wire);
        check(dst.Parsed, "T2.1 环回包解析成功");
        check(dst.EntityRuntimeID == src.EntityRuntimeID, "T2.2 runtime id 一致");
        check(dst.Tick == src.Tick, "T2.3 tick 一致");
        check(dst.Metadata.size() == src.Metadata.size(), "T2.4 元数据条数一致");
        check(dst.Flag(EntityDataKeyFlags, EntityDataFlagSneaking), "T2.5 旗标存活");
        const ActorDataValue* n = dst.Find(EntityDataKeyName);
        check(n && n->s == "Steve", "T2.6 字符串存活");
        const ActorDataValue* c = dst.Find(EntityDataKeyNPCData);
        check(c && c->raw == sampleCompound(), "T2.7 compound 无损回写");
        check(dst.Properties.integers.size() == 1 && dst.Properties.integers[0].value == -42,
              "T2.8 整型属性存活");
    }

    // ---- T3 畸形包必须失败（失败要显式可见，不能静默给半截数据）----
    {
        BinaryWriter bw(32);
        bw.WriteVarUInt64(1);
        bw.WriteVarUInt32(0xFFFFFFFFu);
        SetActorData a;
        a.Deserializ(bw.vect());
        check(!a.Parsed, "T3.1 超大元数据计数被拒");

        BinaryWriter bw2(32);
        bw2.WriteVarUInt64(1);
        bw2.WriteVarUInt32(1);
        bw2.WriteVarUInt32(0);
        bw2.WriteVarUInt32(99);                 // 未知类型：宽度不可知
        SetActorData b;
        b.Deserializ(bw2.vect());
        check(!b.Parsed, "T3.2 未知元数据类型被拒");

        BinaryWriter bw3(8);
        bw3.WriteVarUInt64(1);                  // 只有 runtime id，后面全截断
        SetActorData c;
        c.Deserializ(bw3.vect());
        check(!c.Parsed, "T3.3 截断包被拒");

        BinaryWriter bw4(32);
        bw4.WriteVarUInt64(1);
        bw4.WriteVarUInt32(1);
        bw4.WriteVarUInt32(0);
        bw4.WriteVarUInt32(EntityDataTypeString);
        bw4.WriteVarUInt32(4096);               // 字符串长度远超实际
        bw4.WriteUInt8(0);
        SetActorData d;
        d.Deserializ(bw4.vect());
        check(!d.Parsed, "T3.4 超长字符串被拒");
    }

    // ---- T4 ActorDataStore 按键累计 ----
    {
        ActorDataStore::Clear();
        SetActorData first;
        first.Deserializ(buildSample());
        ActorDataStore::Store(first);

        // 第二条只带 name（增量下发），flags 必须保留。
        BinaryWriter bw(32);
        bw.WriteVarUInt64(12345);
        bw.WriteVarUInt32(1);
        bw.WriteVarUInt32(EntityDataKeyName);
        bw.WriteVarUInt32(EntityDataTypeString);
        bw.WriteStringUTF("Alex");
        bw.WriteVarUInt32(0);                   // integer properties
        bw.WriteVarUInt32(0);                   // float properties
        bw.WriteVarUInt64(1000);
        SetActorData second;
        second.Deserializ(bw.vect());
        ActorDataStore::Store(second);

        check(ActorDataStore::GetFlag(12345, EntityDataKeyFlags, EntityDataFlagSneaking),
              "T4.1 增量下发保留既有旗标");
        SetActorData snap;
        check(ActorDataStore::TryGet(12345, snap), "T4.2 快照可取");
        const ActorDataValue* n = snap.Find(EntityDataKeyName);
        check(n && n->s == "Alex", "T4.3 同名键被新值覆盖");
        check(snap.Tick == 1000u, "T4.4 tick 更新");
        check(!ActorDataStore::GetFlag(999999, EntityDataKeyFlags, EntityDataFlagSneaking),
              "T4.5 未知 runtime id 返回 false");
        ActorDataStore::Clear();
    }

    // ---- T5 SetCompound 编码 -> 环回 ----
    {
        nbt::Tag::Compound compound;
        compound["hp"] = nbt::Tag::FromInt(20);
        const nbt::Tag root = nbt::Tag::FromCompound(std::move(compound));

        SetActorData pkt;
        pkt.EntityRuntimeID = 7;
        std::string error;
        check(pkt.SetCompound(EntityDataKeyNPCData, root, error), "T5.1 SetCompound 成功");

        const std::vector<unsigned char> wire = stripHeader(pkt.Serializ());
        SetActorData back;
        back.Deserializ(wire);
        check(back.Parsed, "T5.2 环回解析成功");
        const ActorDataValue* v = back.Find(EntityDataKeyNPCData);
        check(v && v->nbt.isObject() && v->nbt["hp"].asInt() == 20, "T5.3 compound 内容可读");
    }

    std::printf("---- [ OK ] %d / [FAIL] %d ----\n", g_ok, g_fail);
    return g_fail == 0 ? 0 : 1;
}
