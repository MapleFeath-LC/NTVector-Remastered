#include "StructureTemplateDataResponse.h"
#include "NBT/NbtIo.h"

#include <cerrno>
#include <cstdlib>
#include <limits>
#include <utility>

namespace {

// 有界十进制解析。这里不能用 std::stoi —— 非法数字会抛异常，而输入来自不可信的
// 服务端包（本项目对 std::sto* 的统一要求是「必须有 try 兜底或走无异常路径」）。
// 返回 false 表示非法/越界，调用方丢弃该条目。
bool ParseIndexKey(const std::string& s, int32_t& out)
{
    if (s.empty() || s.size() > 10) return false;
    errno = 0;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0') return false;
    if (v < 0 || v > static_cast<long>(std::numeric_limits<int32_t>::max())) return false;
    out = static_cast<int32_t>(v);
    return true;
}

// 标量 -> 字符串（**原始值**：不带 SNBT 后缀，字符串不加引号）。
// 不要用 nbt::Flatten：那是 SNBT 口径（"0b" / "5s" / "1.5f" / '"CommandBlock"'），
// 拿它去比对 Command / CustomName 这类字段会因引号与后缀而**恒不相等**。
std::string ScalarToRawString(const nbt::Tag& t)
{
    switch (t.type()) {
    case nbt::Type::String: return *t.getIf<std::string>();
    case nbt::Type::Byte:   return std::to_string(static_cast<int>(*t.getIf<int8_t>()));
    case nbt::Type::Short:  return std::to_string(*t.getIf<int16_t>());
    case nbt::Type::Int:    return std::to_string(*t.getIf<int32_t>());
    case nbt::Type::Int64:  return std::to_string(*t.getIf<int64_t>());
    case nbt::Type::Float:  return std::to_string(*t.getIf<float>());
    case nbt::Type::Double: return std::to_string(*t.getIf<double>());
    default:                return std::string();
    }
}

// 递归扁平化（同 nbt::Flatten 的键约定：compound 用点号、list 用 [i]），
// 但值走 ScalarToRawString。
void FlattenRaw(const nbt::Tag& tag, const std::string& path,
                std::map<std::string, std::string>& out)
{
    switch (tag.type()) {
    case nbt::Type::Compound: {
        const auto* c = tag.getIf<nbt::Tag::Compound>();
        if (!c) return;
        if (c->empty() && !path.empty()) { out[path] = "{}"; return; }
        for (const auto& kv : *c) {
            const std::string child = path.empty() ? kv.first : path + "." + kv.first;
            FlattenRaw(kv.second, child, out);
        }
        return;
    }
    case nbt::Type::List: {
        const auto* l = tag.getIf<nbt::Tag::List>();
        if (!l) return;
        const std::string p = path.empty() ? "value" : path;
        out[p] = std::to_string(l->size()) + " items";
        for (size_t i = 0; i < l->size(); ++i) {
            FlattenRaw((*l)[i], p + "[" + std::to_string(i) + "]", out);
        }
        return;
    }
    case nbt::Type::ByteArray:
        out[path.empty() ? "value" : path] =
            std::to_string(tag.getIf<nbt::Tag::ByteArray>()->size()) + " bytes";
        return;
    case nbt::Type::IntArray:
        out[path.empty() ? "value" : path] =
            std::to_string(tag.getIf<nbt::Tag::IntArray>()->size()) + " ints";
        return;
    case nbt::Type::LongArray:
        out[path.empty() ? "value" : path] =
            std::to_string(tag.getIf<nbt::Tag::LongArray>()->size()) + " longs";
        return;
    case nbt::Type::End:
        return;
    default:
        out[path.empty() ? "value" : path] = ScalarToRawString(tag);
        return;
    }
}

// List<整数> -> vector<int32_t>。容忍 Byte/Short/Int64 变体：两处外部实现都用 Int，
// 但结构 NBT 由服务端生成，宽窄不一致时若直接拒绝会把「能读的数据」判成坏包。
bool ReadIntList(const nbt::Tag* t, std::vector<int32_t>& out,
                 std::string& err, const char* what)
{
    if (!t || !t->is(nbt::Type::List)) {
        err = std::string(what) + " is missing or not a list";
        return false;
    }
    const auto* l = t->getIf<nbt::Tag::List>();
    if (!l) {
        err = std::string(what) + " is missing or not a list";
        return false;
    }
    out.clear();
    out.reserve(l->size());
    for (const nbt::Tag& e : *l) {
        switch (e.type()) {
        case nbt::Type::Int:   out.push_back(*e.getIf<int32_t>()); break;
        case nbt::Type::Byte:  out.push_back(*e.getIf<int8_t>());  break;
        case nbt::Type::Short: out.push_back(*e.getIf<int16_t>()); break;
        case nbt::Type::Int64: out.push_back(static_cast<int32_t>(*e.getIf<int64_t>())); break;
        default:
            err = std::string(what) + " contains a non-integer element";
            return false;
        }
    }
    return true;
}

bool ReadInt3(const nbt::Tag* t, int32_t out3[3], std::string& err, const char* what)
{
    std::vector<int32_t> v;
    if (!ReadIntList(t, v, err, what)) return false;
    if (v.size() < 3) {
        err = std::string(what) + " must have 3 elements, got " + std::to_string(v.size());
        return false;
    }
    out3[0] = v[0];
    out3[1] = v[1];
    out3[2] = v[2];
    return true;
}

} // namespace

//  DecodedStructure

int64_t DecodedStructure::PackPos(int32_t x, int32_t y, int32_t z)
{
    // 26/26/12 位打包，与 BlockDataStore::PackPos 同口径（同一把钥匙在两个模块间通用）。
    return  (static_cast<int64_t>(x & 0x3FFFFFF) << 38)
          | (static_cast<int64_t>(z & 0x3FFFFFF) << 12)
          |  static_cast<int64_t>(y & 0xFFF);
}

void DecodedStructure::UnpackPos(int64_t key, int32_t& x, int32_t& y, int32_t& z)
{
    const uint64_t k = static_cast<uint64_t>(key);
    int32_t px = static_cast<int32_t>((k >> 38) & 0x3FFFFFFu);
    if (px & 0x2000000) px |= ~0x3FFFFFF;   // 26 位补码符号扩展
    int32_t pz = static_cast<int32_t>((k >> 12) & 0x3FFFFFFu);
    if (pz & 0x2000000) pz |= ~0x3FFFFFF;
    int32_t py = static_cast<int32_t>(k & 0xFFFu);
    if (py & 0x800) py |= ~0xFFF;           // 12 位补码符号扩展
    x = px; y = py; z = pz;
}

const DecodedStructure::BlockEntity*
DecodedStructure::FindBlockEntity(int32_t x, int32_t y, int32_t z) const
{
    const auto it = blockEntities.find(PackPos(x, y, z));
    return it == blockEntities.end() ? nullptr : &it->second;
}

bool DecodedStructure::IndexToAbsolute(int32_t index, int32_t& x, int32_t& y, int32_t& z) const
{
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) return false;
    const int64_t plane = static_cast<int64_t>(sizeY) * sizeZ;
    const int64_t total = static_cast<int64_t>(sizeX) * plane;
    const int64_t i     = index;
    if (i < 0 || i >= total) return false;
    const int64_t rx  = i / plane;
    const int64_t rem = i % plane;
    const int64_t ry  = rem / sizeZ;
    const int64_t rz  = rem % sizeZ;
    x = originX + static_cast<int32_t>(rx);
    y = originY + static_cast<int32_t>(ry);
    z = originZ + static_cast<int32_t>(rz);
    return true;
}

int32_t DecodedStructure::ForegroundIndexAt(int32_t x, int32_t y, int32_t z) const
{
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) return -1;
    const int64_t rx = static_cast<int64_t>(x) - originX;
    const int64_t ry = static_cast<int64_t>(y) - originY;
    const int64_t rz = static_cast<int64_t>(z) - originZ;
    if (rx < 0 || ry < 0 || rz < 0 || rx >= sizeX || ry >= sizeY || rz >= sizeZ) return -1;
    const int64_t i = rz + ry * sizeZ + rx * static_cast<int64_t>(sizeY) * sizeZ;
    if (i < 0 || i >= static_cast<int64_t>(foreground.size())) return -1;
    return foreground[static_cast<size_t>(i)];
}

std::string DecodedStructure::BlockNameAt(int32_t x, int32_t y, int32_t z) const
{
    const int32_t idx = ForegroundIndexAt(x, y, z);
    if (idx < 0 || static_cast<size_t>(idx) >= palette.size()) return std::string();
    return palette[static_cast<size_t>(idx)].name;
}

std::string DecodedStructure::BlockEntity::GetString(const std::string& key) const
{
    const nbt::Tag* t = nbt.find(key);
    if (!t) return std::string();
    return ScalarToRawString(*t);
}

//  结构 NBT 解码

bool DecodeStructureTag(const nbt::Tag& root, DecodedStructure& out)
{
    out = DecodedStructure{};

    if (!root.is(nbt::Type::Compound)) {
        out.error = "structure root is not a TAG_Compound";
        return false;
    }

    if (const nbt::Tag* fv = root.find("format_version"); fv && fv->is(nbt::Type::Int)) {
        out.formatVersion = *fv->getIf<int32_t>();
    }

    int32_t sz[3] = {0, 0, 0};
    if (!ReadInt3(root.find("size"), sz, out.error, "size")) return false;
    if (sz[0] <= 0 || sz[1] <= 0 || sz[2] <= 0) {
        out.error = "size must be positive, got " + std::to_string(sz[0]) + "x" +
                    std::to_string(sz[1]) + "x" + std::to_string(sz[2]);
        return false;
    }
    out.sizeX = sz[0]; out.sizeY = sz[1]; out.sizeZ = sz[2];

    // 允许 0..3 有符号：y 可为负（主世界 y = -64 起）
    int32_t org[3] = {0, 0, 0};
    if (!ReadInt3(root.find("structure_world_origin"), org, out.error,
                  "structure_world_origin")) {
        return false;
    }
    out.originX = org[0]; out.originY = org[1]; out.originZ = org[2];

    const nbt::Tag* st = root.find("structure");
    if (!st || !st->is(nbt::Type::Compound)) {
        out.error = "missing 'structure' compound";
        return false;
    }

    const nbt::Tag* bi = st->find("block_indices");
    if (!bi || !bi->is(nbt::Type::List)) {
        out.error = "missing 'structure.block_indices'";
        return false;
    }
    const auto* biL = bi->getIf<nbt::Tag::List>();
    if (!biL || biL->size() < 2) {
        out.error = "'structure.block_indices' must have 2 layers (foreground/background), got " +
                    std::to_string(biL ? biL->size() : 0);
        return false;
    }
    if (!ReadIntList(&(*biL)[0], out.foreground, out.error, "block_indices[0]")) return false;
    if (!ReadIntList(&(*biL)[1], out.background, out.error, "block_indices[1]")) return false;

    // 长度必须等于 size 的三元积 —— 不等说明服务端给的是另一种布局，
    // 此时下标反推会**静默给出错误坐标**，故直接判失败而不是继续。
    // ⚠ 先做乘法溢出检查再算三元积。
    // sizeX/Y/Z 只校验了 > 0、没有上限：三个 3000000 就能让
    // 3e6³ = 2.7e19 溢出 INT64_MAX，而**有符号溢出是 UB**，
    // 得到的 expected 可能恰好等于真实长度，于是校验被绕过。
    if (out.sizeX > 0 && out.sizeY > 0 && out.sizeZ > 0 &&
        static_cast<int64_t>(out.sizeY) > (std::numeric_limits<int64_t>::max)() / out.sizeZ) {
        out.error = "structure size product overflows int64";
        return false;
    }
    const int64_t plane = static_cast<int64_t>(out.sizeY) * out.sizeZ;
    if (static_cast<int64_t>(out.sizeX) > (std::numeric_limits<int64_t>::max)() / plane) {
        out.error = "structure size product overflows int64";
        return false;
    }
    const int64_t expected = static_cast<int64_t>(out.sizeX) * plane;
    if (static_cast<int64_t>(out.foreground.size()) != expected) {
        out.error = "block_indices[0] length " + std::to_string(out.foreground.size()) +
                    " != size product " + std::to_string(expected);
        return false;
    }
    if (static_cast<int64_t>(out.background.size()) != expected) {
        out.error = "block_indices[1] length " + std::to_string(out.background.size()) +
                    " != size product " + std::to_string(expected);
        return false;
    }

    const nbt::Tag* palette = st->find("palette");
    const nbt::Tag* def = (palette && palette->is(nbt::Type::Compound))
                              ? palette->find("default") : nullptr;
    if (def && !def->is(nbt::Type::Compound)) def = nullptr;
    if (!def) {
        out.error = "missing 'structure.palette.default'";
        return false;
    }

    if (const nbt::Tag* bp = def->find("block_palette"); bp && bp->is(nbt::Type::List)) {
        for (const nbt::Tag& e : *bp->getIf<nbt::Tag::List>()) {
            DecodedStructure::PaletteEntry pe;
            if (const nbt::Tag* n = e.find("name"); n && n->is(nbt::Type::String)) {
                pe.name = *n->getIf<std::string>();
            }
            if (const nbt::Tag* s = e.find("states")) FlattenRaw(*s, "", pe.states);
            // val 是 Short、version 是 Int（权威：真实存档与 133 回包都是这个宽度）。
            // 容忍 Byte/Int 变体：宽窄不一致时若直接丢弃，会把「能读的数据」判成坏包。
            if (const nbt::Tag* v = e.find("val")) {
                if (const auto* b = v->getIf<int8_t>())       pe.val = *b;
                else if (const auto* h = v->getIf<int16_t>()) pe.val = *h;
                else if (const auto* i = v->getIf<int32_t>()) pe.val = *i;
            }
            if (const nbt::Tag* v = e.find("version")) {
                if (const auto* i = v->getIf<int32_t>())      pe.version = *i;
                else if (const auto* h = v->getIf<int16_t>()) pe.version = *h;
                else if (const auto* b = v->getIf<int8_t>())  pe.version = *b;
            }
            out.palette.push_back(std::move(pe));
        }
    }

    if (const nbt::Tag* bpd = def->find("block_position_data");
        bpd && bpd->is(nbt::Type::Compound)) {
        for (const auto& kv : *bpd->getIf<nbt::Tag::Compound>()) {
            int32_t idx = 0;
            if (!ParseIndexKey(kv.first, idx)) continue;   // 非数字键不属于本格式
            const nbt::Tag* bed = kv.second.find("block_entity_data");
            if (!bed || !bed->is(nbt::Type::Compound)) continue;

            int32_t ax = 0, ay = 0, az = 0;
            if (!out.IndexToAbsolute(idx, ax, ay, az)) continue;   // 下标越界 ⇒ 丢弃该条

            DecodedStructure::BlockEntity be;
            be.x = ax; be.y = ay; be.z = az;
            be.nbt = *bed;
            FlattenRaw(be.nbt, "", be.fields);
            out.blockEntities[DecodedStructure::PackPos(ax, ay, az)] = std::move(be);
        }
    }

    out.ok = true;
    return true;
}

//  StructureTemplateDataResponse(133)

uint32_t StructureTemplateDataResponse::ID() const
{
    return IDStructureTemplateDataResponse;
}

// vector 版：转发到零拷贝重载。
void StructureTemplateDataResponse::Deserializ(const std::vector<unsigned char>& pack)
{
    Deserializ(pack.empty() ? nullptr : pack.data(), pack.size());
}

void StructureTemplateDataResponse::Deserializ(const uint8_t* data, size_t size)
{
    StructureName.clear();
    Success      = false;
    ResponseType = 0;
    RawNBT.clear();
    NBT          = nbt::Tag();
    NBTRootName.clear();
    NBTParsed    = false;
    Error.clear();
    Decoded      = DecodedStructure{};

    BinaryReader br(data, size, BinaryReader::borrow);

    StructureName = br.ReadString();
    Success       = (br.ReadUInt8() != 0);

    if (Success) {
        const size_t avail = br.remaining();
        // 最少形态 = NBT 根 END(1B) + response_type(1B) = 2B。
        // 不足即截断 —— 不在这里硬凑，避免把畸形包当成「空结构且成功」。
        if (avail < 2) {
            Error = "truncated structure template payload (remaining=" +
                    std::to_string(avail) + ")";
        } else {
            const size_t nbtLen = avail - 1;   // 末字节是 response_type，不属于 NBT
            const uint8_t* p = static_cast<const uint8_t*>(br.Read(nbtLen));
            if (!p) {
                Error = "structure template NBT segment unreadable";
            } else {
                RawNBT.assign(p, p + nbtLen);

                nbt::ParseOptions opts;
                opts.encoding = nbt::Encoding::NetworkLittleEndian;
                // 段已按「剩余 - 1」精确切出，理论上无尾随数据；开该项只为对
                // 「服务端多写了一个字节」这类偏差更宽容，不改变 bytesRead 的语义。
                opts.allowTrailingData = true;

                nbt::ParseResult r = nbt::Parse(RawNBT, opts);
                if (!r) {
                    Error = "structure template NBT parse failed: " + r.error.message +
                            " at byte " + std::to_string(r.error.offset);
                } else {
                    NBT         = std::move(r.root);
                    NBTRootName = std::move(r.rootName);
                    NBTParsed   = true;
                    if (!DecodeStructureTag(NBT, Decoded)) {
                        Error = "structure decode failed: " + Decoded.error;
                    }
                }
            }
        }
    }

    ResponseType = br.ReadUInt8();
}
