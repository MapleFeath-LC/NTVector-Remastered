#include "BlockNbtBuilder.h"
#include <cstdint>

#include <json/json.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <vector>

namespace blocknbt {

namespace {

using FT = FieldType;

//  一、方块名 -> (类别, 方块实体 id)
//
//  名字集合与归类：FFM mapping/support_nbt_block.go 的 SupportBlocksPool（逐条照抄）
//  实体 id：neomega block_actors/block_actors.go 的 ID* 常量 +
//           NexusEgo modules/WaterStructure/structure/bdx.go 的 chestBlockNameToID()

struct BlockEntry
{
    const char* Name;      // 小写、带 minecraft: 前缀
    Kind        Kind_;
    const char* EntityId;
};

// 容器：按方块名决定实体 id（NexusEgo chestBlockNameToID 的等价物）
const BlockEntry kBlocks[] = {
    // ---- 命令方块 ----
    {"minecraft:command_block",           Kind::CommandBlock,   "CommandBlock"},
    {"minecraft:chain_command_block",     Kind::CommandBlock,   "CommandBlock"},
    {"minecraft:repeating_command_block", Kind::CommandBlock,   "CommandBlock"},

    // ---- 容器：熔炉族 ----
    {"minecraft:furnace",          Kind::Container, "Furnace"},
    {"minecraft:lit_furnace",      Kind::Container, "Furnace"},
    {"minecraft:blast_furnace",    Kind::Container, "BlastFurnace"},
    {"minecraft:lit_blast_furnace",Kind::Container, "BlastFurnace"},
    {"minecraft:smoker",           Kind::Container, "Smoker"},
    {"minecraft:lit_smoker",       Kind::Container, "Smoker"},
    // ---- 容器：箱子族 ----
    {"minecraft:chest",            Kind::Container, "Chest"},
    {"minecraft:trapped_chest",    Kind::Container, "Chest"},
    {"minecraft:barrel",           Kind::Container, "Barrel"},
    {"minecraft:ender_chest",      Kind::Container, "EnderChest"},
    // ---- 容器：发射器族 ----
    {"minecraft:dispenser",        Kind::Container, "Dispenser"},
    {"minecraft:dropper",          Kind::Container, "Dropper"},
    // ---- 容器：漏斗 ----
    {"minecraft:hopper",           Kind::Container, "Hopper"},
    // ---- 容器：潜影盒（16 色 + 无色，实体 id 统一 ShulkerBox）----
    {"minecraft:undyed_shulker_box",     Kind::Container, "ShulkerBox"},
    {"minecraft:white_shulker_box",      Kind::Container, "ShulkerBox"},
    {"minecraft:orange_shulker_box",     Kind::Container, "ShulkerBox"},
    {"minecraft:magenta_shulker_box",    Kind::Container, "ShulkerBox"},
    {"minecraft:light_blue_shulker_box", Kind::Container, "ShulkerBox"},
    {"minecraft:yellow_shulker_box",     Kind::Container, "ShulkerBox"},
    {"minecraft:lime_shulker_box",       Kind::Container, "ShulkerBox"},
    {"minecraft:pink_shulker_box",       Kind::Container, "ShulkerBox"},
    {"minecraft:gray_shulker_box",       Kind::Container, "ShulkerBox"},
    {"minecraft:light_gray_shulker_box", Kind::Container, "ShulkerBox"},
    {"minecraft:cyan_shulker_box",       Kind::Container, "ShulkerBox"},
    {"minecraft:purple_shulker_box",     Kind::Container, "ShulkerBox"},
    {"minecraft:blue_shulker_box",       Kind::Container, "ShulkerBox"},
    {"minecraft:brown_shulker_box",      Kind::Container, "ShulkerBox"},
    {"minecraft:green_shulker_box",      Kind::Container, "ShulkerBox"},
    {"minecraft:red_shulker_box",        Kind::Container, "ShulkerBox"},
    {"minecraft:black_shulker_box",      Kind::Container, "ShulkerBox"},

    // ---- 告示牌：站立 ----
    // oak_sign / oak_wall_sign 是 Java 侧常见叫法，基岩版真名是 standing_sign /
    // wall_sign；不少调用方（含 VQ 插件的批量 56 包通道）会直接送 oak_sign，
    // 表里没有就 "unsupported block" 整批作废，所以这里做别名。
    {"minecraft:oak_sign",               Kind::Sign, "Sign"},
    {"minecraft:oak_wall_sign",          Kind::Sign, "Sign"},
    {"minecraft:standing_sign",          Kind::Sign, "Sign"},
    {"minecraft:spruce_standing_sign",   Kind::Sign, "Sign"},
    {"minecraft:birch_standing_sign",    Kind::Sign, "Sign"},
    {"minecraft:jungle_standing_sign",   Kind::Sign, "Sign"},
    {"minecraft:acacia_standing_sign",   Kind::Sign, "Sign"},
    {"minecraft:darkoak_standing_sign",  Kind::Sign, "Sign"},
    {"minecraft:mangrove_standing_sign", Kind::Sign, "Sign"},
    {"minecraft:cherry_standing_sign",   Kind::Sign, "Sign"},
    {"minecraft:bamboo_standing_sign",   Kind::Sign, "Sign"},
    {"minecraft:crimson_standing_sign",  Kind::Sign, "Sign"},
    {"minecraft:warped_standing_sign",   Kind::Sign, "Sign"},
    {"minecraft:pale_oak_standing_sign", Kind::Sign, "Sign"},
    // ---- 告示牌：墙上 ----
    {"minecraft:wall_sign",          Kind::Sign, "Sign"},
    {"minecraft:spruce_wall_sign",   Kind::Sign, "Sign"},
    {"minecraft:birch_wall_sign",    Kind::Sign, "Sign"},
    {"minecraft:jungle_wall_sign",   Kind::Sign, "Sign"},
    {"minecraft:acacia_wall_sign",   Kind::Sign, "Sign"},
    {"minecraft:darkoak_wall_sign",  Kind::Sign, "Sign"},
    {"minecraft:mangrove_wall_sign", Kind::Sign, "Sign"},
    {"minecraft:cherry_wall_sign",   Kind::Sign, "Sign"},
    {"minecraft:bamboo_wall_sign",   Kind::Sign, "Sign"},
    {"minecraft:crimson_wall_sign",  Kind::Sign, "Sign"},
    {"minecraft:warped_wall_sign",   Kind::Sign, "Sign"},
    {"minecraft:pale_oak_wall_sign", Kind::Sign, "Sign"},
    // ---- 告示牌：悬挂（实体 id 与普通告示牌**不同**：HangingSign）----
    {"minecraft:oak_hanging_sign",      Kind::Sign, "HangingSign"},
    {"minecraft:spruce_hanging_sign",   Kind::Sign, "HangingSign"},
    {"minecraft:birch_hanging_sign",    Kind::Sign, "HangingSign"},
    {"minecraft:jungle_hanging_sign",   Kind::Sign, "HangingSign"},
    {"minecraft:acacia_hanging_sign",   Kind::Sign, "HangingSign"},
    {"minecraft:dark_oak_hanging_sign", Kind::Sign, "HangingSign"},
    {"minecraft:mangrove_hanging_sign", Kind::Sign, "HangingSign"},
    {"minecraft:cherry_hanging_sign",   Kind::Sign, "HangingSign"},
    {"minecraft:bamboo_hanging_sign",   Kind::Sign, "HangingSign"},
    {"minecraft:crimson_hanging_sign",  Kind::Sign, "HangingSign"},
    {"minecraft:warped_hanging_sign",   Kind::Sign, "HangingSign"},
    {"minecraft:pale_oak_hanging_sign", Kind::Sign, "HangingSign"},

    // ---- 物品展示框 ----
    {"minecraft:frame",      Kind::Frame, "ItemFrame"},
    {"minecraft:glow_frame", Kind::Frame, "GlowItemFrame"},

    // ---- 其余单例 ----
    {"minecraft:structure_block", Kind::StructureBlock, "StructureBlock"},
    {"minecraft:standing_banner", Kind::Banner,         "Banner"},
    {"minecraft:wall_banner",     Kind::Banner,         "Banner"},
    {"minecraft:lectern",         Kind::Lectern,        "Lectern"},
    {"minecraft:jukebox",         Kind::Jukebox,        "Jukebox"},
    {"minecraft:brewing_stand",   Kind::BrewingStand,   "BrewingStand"},
    {"minecraft:crafter",         Kind::Crafter,        "Crafter"},
};

// 去 "minecraft:" 前缀 + 转小写（调用方可能给 "Chest" 或 "minecraft:chest"）
std::string NormalizeBlockName(std::string_view name)
{
    std::string s(name);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (s.rfind("minecraft:", 0) != 0) s = "minecraft:" + s;
    return s;
}

const BlockEntry* FindBlock(std::string_view blockName)
{
    const std::string key = NormalizeBlockName(blockName);
    for (const auto& e : kBlocks) {
        if (key == e.Name) return &e;
    }
    return nullptr;
}

//  二、方块实体 id -> 字段表（NBT 键名 + 标量类型）
//
//  来源：neomega block_actors/*.go 与 general_actors/*.go 的 mapstructure tag + TAG_ 注释。
//  表里**不含**通用三字段（isMovable / CustomName / UserCustomData），
//  它们由 BuildFromJson 无条件补默认值（来源：general_actors/block_actor.go）。
//
//  Items / book / RecordItem / Item / FrontText / BackText / Patterns 等**复合或列表**字段
//  不在此表（类型由 JSON 形态决定），故省略。

const FieldSpec kCommandBlock[] = {
    {"Powered", FT::Byte},            {"auto", FT::Byte},
    {"ConditionMet", FT::Byte},       {"conditionalMode", FT::Byte},
    {"LPCondionalMode", FT::Byte},    {"LPRedstoneMode", FT::Byte},
    {"LPCommandMode", FT::Int},       {"Command", FT::String},
    {"Version", FT::Int},             {"SuccessCount", FT::Int},
    {"LastOutput", FT::String},       {"TrackOutput", FT::Byte},
    {"LastExecution", FT::Int64},     {"TickDelay", FT::Int},
    {"ExecuteOnFirstTick", FT::Byte},
};

const FieldSpec kSign[] = {
    {"IsWaxed", FT::Byte},
};

const FieldSpec kStructureBlock[] = {
    {"isPowered", FT::Byte},          {"data", FT::Int},
    {"redstoneSaveMode", FT::Int},    {"xStructureOffset", FT::Int},
    {"yStructureOffset", FT::Int},    {"zStructureOffset", FT::Int},
    {"xStructureSize", FT::Int},      {"yStructureSize", FT::Int},
    {"zStructureSize", FT::Int},      {"structureName", FT::String},
    {"dataField", FT::String},        {"ignoreEntities", FT::Byte},
    {"includePlayers", FT::Byte},     {"removeBlocks", FT::Byte},
    {"showBoundingBox", FT::Byte},    {"rotation", FT::Byte},
    {"mirror", FT::Byte},             {"animationMode", FT::Byte},
    {"animationSeconds", FT::Float},  {"integrity", FT::Float},
    {"seed", FT::Int64},
};

// 箱子族 = Randomizable(LootTable/LootTableSeed) + Findable/Items + 成对箱字段
const FieldSpec kChest[] = {
    {"LootTable", FT::String},   {"LootTableSeed", FT::Int},
    {"Findable", FT::Byte},
    {"pairlead", FT::Byte},      {"pairx", FT::Int},
    {"pairz", FT::Int},          {"forceunpair", FT::Byte},
    {"CustomSize", FT::Short},
};

const FieldSpec kShulkerBox[] = {
    {"LootTable", FT::String},   {"LootTableSeed", FT::Int},
    {"Findable", FT::Byte},
    {"pairlead", FT::Byte},      {"pairx", FT::Int},
    {"pairz", FT::Int},          {"forceunpair", FT::Byte},
    {"CustomSize", FT::Short},
    {"facing", FT::Byte},
};

const FieldSpec kFurnace[] = {
    {"BurnDuration", FT::Short}, {"BurnTime", FT::Short},
    {"CookTime", FT::Short},     {"StoredXPInt", FT::Int},
    {"LootTable", FT::String},   {"LootTableSeed", FT::Int},
};

const FieldSpec kDispenser[] = {
    {"LootTable", FT::String},   {"LootTableSeed", FT::Int},
};

const FieldSpec kHopper[] = {
    {"TransferCooldown", FT::Int}, {"MoveItemSpeed", FT::Short},
};

const FieldSpec kBrewingStand[] = {
    {"CookTime", FT::Short}, {"FuelAmount", FT::Short}, {"FuelTotal", FT::Short},
};

const FieldSpec kLectern[] = {
    {"hasBook", FT::Byte}, {"page", FT::Int}, {"totalPages", FT::Int},
};

const FieldSpec kBanner[] = {
    {"Base", FT::Int}, {"Type", FT::Int},
};

const FieldSpec kItemFrame[] = {
    {"ItemDropChance", FT::Float}, {"ItemRotation", FT::Float},
};

// 合成器：neomega 未覆盖（1.20.5+ 新增）。字段取自 FFM nbt_parser/block/crafter.go
// （ContainerInfo + DisabledSlots）+ Bedrock 协议惯例（crafting_ticks_remaining / triggered）。
const FieldSpec kCrafter[] = {
    {"disabled_slots", FT::Short},
    {"crafting_ticks_remaining", FT::Int},
    {"triggered", FT::Byte},
    {"LootTable", FT::String}, {"LootTableSeed", FT::Int},
};

struct SchemaEntry
{
    const char*       EntityId;
    const FieldSpec*  Fields;
    size_t            Count;
};

const SchemaEntry kSchemas[] = {
    {"CommandBlock",   kCommandBlock,   std::size(kCommandBlock)},
    {"Sign",           kSign,           std::size(kSign)},
    {"HangingSign",    kSign,           std::size(kSign)},
    {"StructureBlock", kStructureBlock, std::size(kStructureBlock)},
    {"Chest",          kChest,          std::size(kChest)},
    {"Barrel",         kChest,          std::size(kChest)},
    {"EnderChest",     kChest,          std::size(kChest)},
    {"ShulkerBox",     kShulkerBox,     std::size(kShulkerBox)},
    {"Furnace",        kFurnace,        std::size(kFurnace)},
    {"BlastFurnace",   kFurnace,        std::size(kFurnace)},
    {"Smoker",         kFurnace,        std::size(kFurnace)},
    {"Dispenser",      kDispenser,      std::size(kDispenser)},
    {"Dropper",        kDispenser,      std::size(kDispenser)},
    {"Hopper",         kHopper,         std::size(kHopper)},
    {"BrewingStand",   kBrewingStand,   std::size(kBrewingStand)},
    {"Lectern",        kLectern,        std::size(kLectern)},
    {"Banner",         kBanner,         std::size(kBanner)},
    {"ItemFrame",      kItemFrame,      std::size(kItemFrame)},
    {"GlowItemFrame",  kItemFrame,      std::size(kItemFrame)},
    {"Crafter",        kCrafter,        std::size(kCrafter)},
};

//  三、JSON -> nbt::Tag

constexpr int    kMaxDepth    = 32;
constexpr size_t kMaxElements = 65536;

// 显式类型标注：{"__t":"short","v":255}
constexpr const char* kTypeKey  = "__t";
constexpr const char* kValueKey = "v";

bool LookupHint(const FieldSpec* fields, size_t count, const std::string& key,
                FT& type, bool& found)
{
    found = false;
    if (!fields) return true;
    for (size_t i = 0; i < count; ++i) {
        if (key == fields[i].Name) {
            type = fields[i].Type;
            found = true;
            return true;
        }
    }
    return true;
}

bool ParseTypeName(const std::string& s, FT& out)
{
    if (s == "byte")   { out = FT::Byte;   return true; }
    if (s == "short")  { out = FT::Short;  return true; }
    if (s == "int")    { out = FT::Int;    return true; }
    if (s == "long")   { out = FT::Int64;  return true; }
    if (s == "float")  { out = FT::Float;  return true; }
    if (s == "double") { out = FT::Double; return true; }
    if (s == "string") { out = FT::String; return true; }
    return false;
}

bool ConvertValue(const Json::Value& v, FT hint, bool hasHint,
                  nbt::Tag& out, const std::string& path, std::string& error, int depth);

// 数组 → List：元素类型取**首元素**的类型（NBT 的 List 是同质的）。
// 空数组用 TAG_End 作元素类型（NBT 允许，反序列化侧表现为空列表）。
bool ConvertArray(const Json::Value& arr, nbt::Tag& out,
                  const std::string& path, std::string& error, int depth)
{
    if (arr.size() > kMaxElements) {
        error = path + ": array too large (" + std::to_string(arr.size()) + ")";
        return false;
    }
    nbt::Tag::List list;
    list.reserve(arr.size());
    nbt::Type elemType = nbt::Type::End;
    for (Json::ArrayIndex i = 0; i < arr.size(); ++i) {
        nbt::Tag item;
        if (!ConvertValue(arr[i], FT::Int, false, item, path + "[" + std::to_string(i) + "]",
                          error, depth + 1)) {
            return false;
        }
        if (i == 0) elemType = item.type();
        else if (item.type() != elemType) {
            // 异构数组：NBT 表达不了。拒绝而不是静默丢字段 —— 静默丢会让「写成功」变成假象。
            error = path + "[" + std::to_string(i) + "]: NBT list must be homogeneous (have " +
                    std::to_string(static_cast<int>(elemType)) + ", got " +
                    std::to_string(static_cast<int>(item.type())) + ")";
            return false;
        }
        list.push_back(std::move(item));
    }
    out = nbt::Tag::FromList(elemType, std::move(list));
    return true;
}

bool ConvertObject(const Json::Value& obj, nbt::Tag& out,
                   const std::string& path, std::string& error, int depth)
{
    if (obj.size() > kMaxElements) {
        error = path + ": object too large (" + std::to_string(obj.size()) + ")";
        return false;
    }
    nbt::Tag::Compound compound;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        const std::string key = it.name();
        nbt::Tag child;
        if (!ConvertValue(*it, FT::Int, false, child, path.empty() ? key : path + "." + key,
                          error, depth + 1)) {
            return false;
        }
        compound[key] = std::move(child);
    }
    out = nbt::Tag::FromCompound(std::move(compound));
    return true;
}

bool ConvertValue(const Json::Value& v, FT hint, bool hasHint,
                  nbt::Tag& out, const std::string& path, std::string& error, int depth)
{
    if (depth > kMaxDepth) {
        error = path + ": nesting too deep";
        return false;
    }

    // 显式类型标注优先
    if (v.isObject() && v.isMember(kTypeKey) && v.isMember(kValueKey)) {
        const Json::Value& t = v[kTypeKey];
        if (!t.isString()) {
            error = path + ": `" + kTypeKey + "` must be a string";
            return false;
        }
        FT explicitType{};
        if (!ParseTypeName(t.asString(), explicitType)) {
            error = path + ": unknown `" + kTypeKey + "` = " + t.asString();
            return false;
        }
        return ConvertValue(v[kValueKey], explicitType, true, out, path, error, depth + 1);
    }

    if (v.isBool()) {
        // NBT 无 bool 类型，协议惯例是 Byte 0/1
        out = nbt::Tag::FromByte(static_cast<int8_t>(v.asBool() ? 1 : 0));
        return true;
    }

    if (v.isIntegral() || v.isInt64() || v.isUInt64()) {
        // Json::UInt64 超过 INT64_MAX 时 static_cast 会回绕成负数（实现定义/符号错乱）。
        // 先判范围：超出即报错，不把畸形值写进 NBT。
        if (v.isUInt64() && v.asUInt64() > static_cast<Json::UInt64>(INT64_MAX)) {
            error = path + ": integer exceeds int64 range";
            return false;
        }
        const int64_t i = v.isUInt64() ? static_cast<int64_t>(v.asUInt64()) : v.asInt64();
        FT t = hasHint ? hint : FT::Int;
        // ⚠ 每个宽度都要先查范围再转。原来 Byte/Short/Int 直接 static_cast：
        // schema 标 Short 而值是 300 时会**静默**变成 44；{"__t":"byte","v":255} 变成 -1。
        // 服务端收到的是另一个值，而接口回 success —— 这种错误无法从调用端发现。
        switch (t) {
        case FT::Byte:
            if (i < INT8_MIN || i > INT8_MAX) {
                error = path + ": byte out of range [-128,127]";
                return false;
            }
            out = nbt::Tag::FromByte(static_cast<int8_t>(i));
            return true;
        case FT::Short:
            if (i < INT16_MIN || i > INT16_MAX) {
                error = path + ": short out of range [-32768,32767]";
                return false;
            }
            out = nbt::Tag::FromShort(static_cast<int16_t>(i));
            return true;
        case FT::Int64: out = nbt::Tag::FromInt64(i);                      return true;
        case FT::Float: out = nbt::Tag::FromFloat(static_cast<float>(i));   return true;
        case FT::Double:out = nbt::Tag::FromDouble(static_cast<double>(i)); return true;
        case FT::String:
            error = path + ": expects a string but got a number";
            return false;
        case FT::Int:
        default:
            // 无 hint 时：超 int32 自动升为 Int64（不静默截断）
            if (!hasHint && (i > 2147483647LL || i < -2147483648LL)) {
                out = nbt::Tag::FromInt64(i);
            } else {
                // 有 hint 声明是 Int 时也要查：超范围就报错，不截断
                if (i > 2147483647LL || i < -2147483648LL) {
                    error = path + ": int out of range [-2147483648,2147483647]";
                    return false;
                }
                out = nbt::Tag::FromInt(static_cast<int32_t>(i));
            }
            return true;
        }
    }

    if (v.isDouble()) {
        FT t = hasHint ? hint : FT::Double;
        if (t == FT::Float)  { out = nbt::Tag::FromFloat(static_cast<float>(v.asDouble())); return true; }
        if (t == FT::Double) { out = nbt::Tag::FromDouble(v.asDouble());                    return true; }
        // schema 说是整数但 JSON 给了小数：拒绝（静默取整会让 `integrity: 0.5` 变成 0）
        error = path + ": expects an integer but got a fractional number";
        return false;
    }

    if (v.isString()) {
        if (hasHint && hint != FT::String) {
            error = path + ": expects a number but got a string";
            return false;
        }
        out = nbt::Tag::FromString(v.asString());
        return true;
    }

    if (v.isArray())  return ConvertArray(v, out, path, error, depth);
    if (v.isObject()) return ConvertObject(v, out, path, error, depth);

    if (v.isNull()) {
        error = path + ": JSON null has no NBT counterpart (omit the key instead)";
        return false;
    }

    error = path + ": unsupported JSON value";
    return false;
}

} // namespace

//  公开接口

Kind KindOf(std::string_view blockName)
{
    const BlockEntry* e = FindBlock(blockName);
    return e ? e->Kind_ : Kind::Unknown;
}

const char* BlockEntityIdOf(std::string_view blockName)
{
    const BlockEntry* e = FindBlock(blockName);
    return e ? e->EntityId : nullptr;
}

const char* KindName(Kind kind)
{
    switch (kind) {
    case Kind::CommandBlock:   return "command_block";
    case Kind::Container:      return "container";
    case Kind::Sign:           return "sign";
    case Kind::Frame:          return "frame";
    case Kind::StructureBlock: return "structure_block";
    case Kind::Banner:         return "banner";
    case Kind::Lectern:        return "lectern";
    case Kind::Jukebox:        return "jukebox";
    case Kind::BrewingStand:   return "brewing_stand";
    case Kind::Crafter:        return "crafter";
    case Kind::Unknown:
    default:                   return "unknown";
    }
}

bool IsSupportedBlock(std::string_view blockName)
{
    return KindOf(blockName) != Kind::Unknown;
}

const FieldSpec* FieldsOfEntityId(std::string_view entityId, size_t& count)
{
    for (const auto& s : kSchemas) {
        if (entityId == s.EntityId) {
            count = s.Count;
            return s.Fields;
        }
    }
    count = 0;
    return nullptr;
}

bool BuildFromJson(std::string_view blockName, const std::string& json,
                   nbt::Tag& out, std::string& error)
{
    error.clear();

    const char* entityId = BlockEntityIdOf(blockName);
    if (!entityId) {
        error = "unsupported block: " + std::string(blockName);
        return false;
    }

    Json::Value root;
    {
        Json::CharReaderBuilder builder;
        builder["collectComments"] = false;
        std::string errs;
        Json::String jsonStr = json;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        if (!reader->parse(jsonStr.data(), jsonStr.data() + jsonStr.size(), &root, &errs)) {
            error = "invalid JSON: " + errs;
            return false;
        }
    }
    if (!root.isObject()) {
        error = "block NBT must be a JSON object";
        return false;
    }

    size_t fieldCount = 0;
    const FieldSpec* fields = FieldsOfEntityId(entityId, fieldCount);

    nbt::Tag::Compound compound;

    // 通用三字段默认值（neomega general_actors/block_actor.go：
    //   isMovable=TAG_Byte(1)=1, CustomName=TAG_String="", UserCustomData=TAG_String=""）
    // 调用方给了就覆盖，没给就补 —— 缺这三个字段的方块实体在部分服务端上会被判为畸形。
    compound["isMovable"]      = nbt::Tag::FromByte(1);
    compound["CustomName"]     = nbt::Tag::FromString("");
    compound["UserCustomData"] = nbt::Tag::FromString("");

    for (auto it = root.begin(); it != root.end(); ++it) {
        const std::string key = it.name();
        FT hint{};
        bool hasHint = false;
        LookupHint(fields, fieldCount, key, hint, hasHint);

        nbt::Tag child;
        if (!ConvertValue(*it, hint, hasHint, child, key, error, 0)) {
            return false;
        }
        compound[key] = std::move(child);
    }

    // 注入 id（调用方显式给了就尊重调用方 —— 少数自定义方块实体需要别的 id）
    if (compound.find("id") == compound.end()) {
        compound["id"] = nbt::Tag::FromString(entityId);
    }

    out = nbt::Tag::FromCompound(std::move(compound));
    return true;
}

bool BuildFromJsonRaw(const std::string& json, nbt::Tag& out, std::string& error)
{
    error.clear();

    Json::Value root;
    {
        Json::CharReaderBuilder builder;
        builder["collectComments"] = false;
        std::string errs;
        Json::String jsonStr = json;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        if (!reader->parse(jsonStr.data(), jsonStr.data() + jsonStr.size(), &root, &errs)) {
            error = "invalid JSON: " + errs;
            return false;
        }
    }
    if (!root.isObject()) {
        error = "block entity NBT must be a JSON object";
        return false;
    }
    return ConvertObject(root, out, "", error, 0);
}

} // namespace blocknbt
