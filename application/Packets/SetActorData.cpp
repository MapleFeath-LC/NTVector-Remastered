#include "SetActorData.h"

#include "NBT/NbtIo.h"        // nbt::Write（SetCompound 编码 CompoundTag）
#include "ProtocolWrite.h"    // pkt_io::WriteBlockPos
#include "SubChunkClient.h"   // SubChunkClient::Reader（带边界检查的读取原语）
#include <cstring>
#include <utility>

namespace {

// 读数上限：每个元数据条目至少 3 字节（key+type+value），属性条目至少 2 字节。
// 畸形包可以声明 count=0xFFFFFFFF，不校验会让 reserve() 直接申请数十 GB。
// 判据与 AddPlayerTail.h::sane_count 一致：条目数不可能超过剩余字节数。
bool sane_count(const SubChunkClient::Reader& r, uint64_t count) {
    return count <= (uint64_t)(r.n - r.off);
}

float read_f32le(SubChunkClient::Reader& r) {
    const uint32_t u = r.u32le();
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

}  // namespace

const ActorDataValue* SetActorData::Find(uint32_t key) const {
    const auto it = Metadata.find(key);
    return it == Metadata.end() ? nullptr : &it->second;
}

bool SetActorData::Flag(uint32_t key, uint32_t bit) const {
    const ActorDataValue* v = Find(key);
    if (!v || bit >= 64) return false;
    const uint64_t mask = (uint64_t)1 << bit;
    if (v->type == EntityDataTypeByte) {
        return (static_cast<uint32_t>(static_cast<uint8_t>(v->i)) & static_cast<uint32_t>(mask)) != 0;
    }
    return (static_cast<uint64_t>(v->i) & mask) != 0;
}

void SetActorData::SetFlag(uint32_t key, uint32_t bit, bool on) {
    if (bit >= 64) return;
    auto it = Metadata.find(key);
    if (it == Metadata.end()) {
        ActorDataValue v;
        // PlayerFlags 是 byte 宽位域（neomega EntityMetadata.Flag 的 switch 分支），
        // 其余旗标键是 int64 宽 —— 默认类型必须选对，否则写出的值宽度对不上。
        v.type = (key == EntityDataKeyPlayerFlags) ? EntityDataTypeByte : EntityDataTypeInt64;
        it = Metadata.emplace(key, std::move(v)).first;
    }
    const uint64_t mask = (uint64_t)1 << bit;
    if (it->second.type == EntityDataTypeByte) {
        uint8_t cur = static_cast<uint8_t>(it->second.i);
        if (on) cur = static_cast<uint8_t>(cur | (uint8_t)(mask & 0xFFu));
        else cur = static_cast<uint8_t>(cur & (uint8_t)~(mask & 0xFFu));
        it->second.i = static_cast<int64_t>(static_cast<int8_t>(cur));
        return;
    }
    if (on) it->second.i = static_cast<int64_t>(static_cast<uint64_t>(it->second.i) | mask);
    else it->second.i = static_cast<int64_t>(static_cast<uint64_t>(it->second.i) & ~mask);
}

bool SetActorData::SetCompound(uint32_t key, const nbt::Tag& tag, std::string& error) {
    error.clear();
    // 空根名：与 BlockActorData 同一实证结论（gophertunnel 的 Encode 走 marshal(val, "")）。
    nbt::WriteResult wr = nbt::Write(tag, std::string{}, nbt::Encoding::NetworkLittleEndian);
    if (!wr) {
        error = wr.error.empty() ? std::string("nbt encode failed") : wr.error;
        return false;
    }

    ActorDataValue v;
    v.type = EntityDataTypeCompoundTag;
    v.raw = std::move(wr.data);

    // 解析一份 Json 视图供读取侧使用；解析失败不算错误（raw 已是权威，发包照样能发），
    // 但错误串要留下来，避免「写进去了却读不出来」变成静默问题。
    if (!v.raw.empty()) {
        // 与 Deserializ 同一形态：root 类型字节 + 根名 + 复合内容。
        SubChunkClient::Reader r(v.raw.data(), v.raw.size());
        if (!r.avail(1) || r.u8() != 10) {
            error = "compound metadata written but not re-readable";
        } else {
            uint64_t nameLen = 0;
            if (!r.varint_checked(nameLen) || !r.avail64(nameLen)) {
                error = "compound metadata written but not re-readable";
            } else {
                r.skip(static_cast<size_t>(nameLen));
                Json::Value root;
                if (!NetworkNbt::ReadCompound(r, root)) {
                    error = "compound metadata written but not re-readable";
                }
                v.nbt = std::move(root);
            }
        }
    }

    Metadata[key] = std::move(v);
    return true;
}

void SetActorData::Deserializ(const std::vector<unsigned char>& pack)
{
    EntityRuntimeID = 0;
    Tick = 0;
    Metadata.clear();
    Properties = ActorProperties{};
    Error.clear();
    Parsed = false;

    if (pack.empty()) {
        Error = "empty SetActorData payload";
        return;
    }

    SubChunkClient::Reader r(pack.data(), pack.size());
    uint64_t v = 0;

    if (!r.varint_checked(v)) { Error = "truncated entity runtime id"; return; }
    EntityRuntimeID = v;

    if (!r.varint_checked(v)) { Error = "truncated metadata count"; return; }
    if (!sane_count(r, v)) { Error = "metadata count exceeds payload"; return; }

    for (uint64_t i = 0; i < v; ++i) {
        uint64_t key = 0, type = 0;
        if (!r.varint_checked(key)) { Error = "truncated metadata key"; return; }
        if (!r.varint_checked(type)) { Error = "truncated metadata type"; return; }

        ActorDataValue val;
        val.type = static_cast<uint32_t>(type);

        switch (type) {
        case EntityDataTypeByte:
            if (!r.avail(1)) { Error = "truncated byte metadata"; return; }
            val.i = static_cast<int64_t>(static_cast<int8_t>(r.u8()));
            break;
        case EntityDataTypeInt16: {
            if (!r.avail(2)) { Error = "truncated int16 metadata"; return; }
            // ⚠ 原来写的是 r.u8() | (r.u8() << 8)：两次 r.u8() 都会推进游标，
            // 而 '|' 两侧无序列点 ⇒ 未定义行为；MSVC 实测先算右操作数，
            // 得到的是**高字节在前**的交换值（所有 Int16 元数据都错）。
            // 分开取两次并按小端拼。
            const uint8_t lo = r.u8();
            const uint8_t hi = r.u8();
            val.i = static_cast<int64_t>(static_cast<int16_t>(
                static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8))));
            break;
        }
        case EntityDataTypeInt32: {
            uint64_t raw = 0;
            if (!r.varint_checked(raw)) { Error = "truncated int32 metadata"; return; }
            val.i = static_cast<int64_t>(static_cast<int32_t>(SubChunkClient::zigzagv(raw)));
            break;
        }
        case EntityDataTypeFloat32:
            if (!r.avail(4)) { Error = "truncated float metadata"; return; }
            val.f = read_f32le(r);
            break;
        case EntityDataTypeString: {
            uint64_t len = 0;
            if (!r.varint_checked(len)) { Error = "truncated string length"; return; }
            if (!r.avail64(len)) { Error = "string metadata exceeds payload"; return; }
            val.s.assign(reinterpret_cast<const char*>(r.take(static_cast<size_t>(len))),
                         static_cast<size_t>(len));
            break;
        }
        case EntityDataTypeCompoundTag: {
            // ⚠ 复合标签的线上形态是「root 类型字节 + 根名（空串）+ 复合内容 + TAG_End」，
            //   **没有**长度前缀 —— 权威证据：neomega reader.go:279-287 的 NBT() 直接用
            //   nbt.NewDecoderWithEncoding(r.r, encoding).Decode(m) 从流上解码（Decode 自己
            //   读 root 的 type 与 name）；writer.go:263 对称。
            //   NetworkNbt::ReadCompound 只吃「复合内容」（不含 root 头），直接调用会把
            //   0x0A 当成第一个字段的类型 ⇒ 后面全错位且**不报错**（实测 T5.2/T5.3 失败）。
            //   原始切片按「解析消耗掉的字节数」回推，供 Serializ 无损回写。
            const size_t before = r.off;
            if (!r.avail(1)) { Error = "truncated compound metadata"; return; }
            const uint8_t rootType = r.u8();
            if (rootType != 10) { Error = "compound metadata root type is not TAG_Compound"; return; }
            uint64_t nameLen = 0;
            if (!r.varint_checked(nameLen)) { Error = "truncated compound root name"; return; }
            if (!r.avail64(nameLen)) { Error = "compound root name exceeds payload"; return; }
            r.skip(static_cast<size_t>(nameLen));
            Json::Value root;
            if (!NetworkNbt::ReadCompound(r, root)) { Error = "malformed compound metadata"; return; }
            val.nbt = std::move(root);
            val.raw.assign(r.p + before, r.p + r.off);
            break;
        }
        case EntityDataTypeBlockPos: {
            uint64_t x = 0, y = 0, z = 0;
            if (!r.varint_checked(x) || !r.varint_checked(y) || !r.varint_checked(z)) {
                Error = "truncated block pos metadata";
                return;
            }
            val.pos.x = static_cast<int>(SubChunkClient::zigzagv(x));
            val.pos.y = static_cast<int>(y);              // y 是无符号 varint
            val.pos.z = static_cast<int>(SubChunkClient::zigzagv(z));
            break;
        }
        case EntityDataTypeInt64: {
            uint64_t raw = 0;
            if (!r.varint_checked(raw)) { Error = "truncated int64 metadata"; return; }
            val.i = SubChunkClient::zigzagv(raw);
            break;
        }
        case EntityDataTypeVec3:
            if (!r.avail(12)) { Error = "truncated vec3 metadata"; return; }
            val.v3.x = read_f32le(r);
            val.v3.y = read_f32le(r);
            val.v3.z = read_f32le(r);
            break;
        default:
            // 未知类型宽度不可知：继续读必然全盘错位，且不会报错。
            Error = "unknown metadata type " + std::to_string(type);
            return;
        }

        Metadata[static_cast<uint32_t>(key)] = std::move(val);
    }

    // ---- EntityProperties ----
    if (!r.varint_checked(v)) { Error = "truncated integer property count"; return; }
    if (!sane_count(r, v)) { Error = "integer property count exceeds payload"; return; }
    Properties.integers.reserve(static_cast<size_t>(v));
    for (uint64_t i = 0; i < v; ++i) {
        uint64_t index = 0, value = 0;
        if (!r.varint_checked(index)) { Error = "truncated property index"; return; }
        if (!r.varint_checked(value)) { Error = "truncated property value"; return; }
        Properties.integers.push_back(
            IntegerProperty{static_cast<uint32_t>(index),
                            static_cast<int32_t>(SubChunkClient::zigzagv(value))});
    }

    if (!r.varint_checked(v)) { Error = "truncated float property count"; return; }
    // 每条 float 属性至少 5 字节（index varint + f32），比 sane_count 严一档。
    if (v > (uint64_t)(r.n - r.off) / 5) { Error = "float property count exceeds payload"; return; }
    Properties.floats.reserve(static_cast<size_t>(v));
    for (uint64_t i = 0; i < v; ++i) {
        uint64_t index = 0;
        if (!r.varint_checked(index)) { Error = "truncated property index"; return; }
        if (!r.avail(4)) { Error = "truncated property value"; return; }
        Properties.floats.push_back(
            FloatProperty{static_cast<uint32_t>(index), read_f32le(r)});
    }

    if (!r.varint_checked(v)) { Error = "truncated tick"; return; }
    Tick = v;

    Parsed = true;
}

std::vector<unsigned char> SetActorData::Serializ()
{
    BinaryWriter bw(64);
    bw.WriteVarUInt32(ID());
    bw.WriteVarUInt64(EntityRuntimeID);

    bw.WriteVarUInt32(static_cast<uint32_t>(Metadata.size()));
    for (const auto& kv : Metadata) {
        bw.WriteVarUInt32(kv.first);
        const ActorDataValue& val = kv.second;
        bw.WriteVarUInt32(val.type);
        switch (val.type) {
        case EntityDataTypeByte:
            bw.WriteUInt8(static_cast<unsigned char>(static_cast<int8_t>(val.i)));
            break;
        case EntityDataTypeInt16:
            bw.WriteUInt16(static_cast<unsigned short>(static_cast<int16_t>(val.i)));
            break;
        case EntityDataTypeInt32:
            bw.WriteVarInt32(static_cast<int32_t>(val.i));      // 写侧 zigzag
            break;
        case EntityDataTypeFloat32:
            bw.WriteFloat(val.f);
            break;
        case EntityDataTypeString:
            bw.WriteStringUTF(val.s);
            break;
        case EntityDataTypeCompoundTag:
            if (!val.raw.empty()) bw.Write(val.raw.data(), val.raw.size());
            else bw.WriteUInt8(0x00);                            // 空 compound：TAG_End
            break;
        case EntityDataTypeBlockPos:
            pkt_io::WriteBlockPos(bw, val.pos);
            break;
        case EntityDataTypeInt64:
            bw.WriteVarInt64(val.i);                             // 写侧 zigzag64
            break;
        case EntityDataTypeVec3:
            bw.WriteVec3(val.v3);
            break;
        default:
            // 未知类型：值不写。解析侧同样拒绝未知类型，故这里不会产生可解析的坏包。
            break;
        }
    }

    bw.WriteVarUInt32(static_cast<uint32_t>(Properties.integers.size()));
    for (const auto& p : Properties.integers) {
        bw.WriteVarUInt32(p.index);
        bw.WriteVarInt32(p.value);                               // zigzag32
    }
    bw.WriteVarUInt32(static_cast<uint32_t>(Properties.floats.size()));
    for (const auto& p : Properties.floats) {
        bw.WriteVarUInt32(p.index);
        bw.WriteFloat(p.value);
    }

    bw.WriteVarUInt64(Tick);
    return bw.vect();
}
