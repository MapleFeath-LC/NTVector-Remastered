#include "PlayerList.h"

#include <cstring>

namespace {

// 数组计数（协议里是 li32）来自网络：夹到剩余字节可支撑的上限。
// minBytesPerElement = 该数组每个元素**最少**占多少字节（元素越小越危险）：
// 只按 1 字节/元素估算会让 Animations(≥21B)/PersonaPiece(≥6B) 这类
// 大元素数组的计数放大到剩余字节数，随后 reserve() 一次申请数百 MB。
// 截断包在循环前用同一个下界判断，读不完就停，不再 push 出「空条目」。
size_t readListCount(BinaryReader& br, size_t minBytesPerElement)
{
    const int32_t count = br.ReadInt32();
    if (count <= 0) return 0;
    const size_t wanted = static_cast<size_t>(count);
    const size_t perElement = minBytesPerElement ? minBytesPerElement : 1;
    const size_t feasible = br.remaining() / perElement;
    return wanted < feasible ? wanted : feasible;
}

// SkinImage: width(li32) + height(li32) + data(ByteArray，varint 长度前缀)
void readSkinImage(BinaryReader& br, PlayerSkinImage& image)
{
    image.Width = br.ReadInt32();
    image.Height = br.ReadInt32();
    br.ReadByteSlice(image.Data);
}

void writeSkinImage(BinaryWriter& bw, const PlayerSkinImage& image)
{
    bw.WriteInt32(image.Width);
    bw.WriteInt32(image.Height);
    bw.WriteByteSlice(image.Data.data(), image.Data.size());
}

// ===== 读取皮肤（minecraft-data 1.21.120 Skin，逐字段对应） =====
void readSkin(BinaryReader& br, PlayerSkin& skin)
{
    br.ReadStringUTF(skin.SkinID);
    br.ReadStringUTF(skin.PlayFabID);
    br.ReadStringUTF(skin.SkinResourcePatch);

    readSkinImage(br, skin.SkinImage);
    // 兼容视图：旧调用点按扁平字段取皮肤图像
    skin.SkinImageWidth = skin.SkinImage.Width;
    skin.SkinImageHeight = skin.SkinImage.Height;
    skin.SkinData = skin.SkinImage.Data;

    // 单个动画 = SkinImage(4+4+1+data) + int32(4) + float(4) + float(4) = 至少 21 字节
    const size_t animationCount = readListCount(br, 21);
    skin.Animations.clear();
    skin.Animations.reserve(animationCount);
    for (size_t i = 0; i < animationCount; ++i) {
        if (br.remaining() < 21) break;   // 截断包：不再产出半成品条目
        PlayerSkinAnimation animation;
        readSkinImage(br, animation.SkinImage);
        animation.AnimationType = br.ReadInt32();
        animation.AnimationFrames = br.ReadFloat();
        animation.ExpressionType = br.ReadFloat();
        skin.Animations.push_back(std::move(animation));
    }
    skin.AnimationCount = static_cast<uint32_t>(skin.Animations.size());

    readSkinImage(br, skin.CapeImage);
    skin.CapeImageWidth = skin.CapeImage.Width;
    skin.CapeImageHeight = skin.CapeImage.Height;
    // 兼容视图：旧接口把披风数据当字符串用；空数据时显式 clear，
    // 避免拿 (nullptr, 0) 去 assign（严格按标准是无效区间）
    skin.CapeData.clear();
    if (!skin.CapeImage.Data.empty()) {
        skin.CapeData.assign(reinterpret_cast<const char*>(skin.CapeImage.Data.data()),
                             skin.CapeImage.Data.size());
    }

    br.ReadStringUTF(skin.GeometryData);
    br.ReadStringUTF(skin.GeometryDataVersion);
    br.ReadStringUTF(skin.AnimationData);
    br.ReadStringUTF(skin.CapeID);
    br.ReadStringUTF(skin.FullID);
    br.ReadStringUTF(skin.ArmSize);
    br.ReadStringUTF(skin.SkinColour);

    skin.SkinGeometry.assign(skin.GeometryData.begin(), skin.GeometryData.end());
    skin.GeometryDataEngineVersion.assign(skin.GeometryDataVersion.begin(), skin.GeometryDataVersion.end());

    // personal_pieces：结构体列表，同时铺平出旧接口要的字符串列表
    const size_t personaCount = readListCount(br, 6);
    skin.PersonaPieceRecords.clear();
    skin.PersonaPieceRecords.reserve(personaCount);
    skin.PersonaPieces.clear();
    skin.PersonaPieces.reserve(personaCount);
    for (size_t i = 0; i < personaCount; ++i) {
        if (br.remaining() < 6) break;    // 5 个 string(≥1) + bool
        PlayerPersonaPiece piece;
        br.ReadStringUTF(piece.PieceID);
        br.ReadStringUTF(piece.PieceType);
        br.ReadStringUTF(piece.PackID);
        br.ReadBool(piece.IsDefaultPiece);
        br.ReadStringUTF(piece.ProductID);
        skin.PersonaPieces.push_back(piece.PieceID);
        skin.PersonaPieceRecords.push_back(std::move(piece));
    }

    // piece_tint_colors：结构体列表（每组带自己的颜色数组），同时铺平成字符串列表
    const size_t tintGroupCount = readListCount(br, 1);
    skin.PieceTintColorRecords.clear();
    skin.PieceTintColorRecords.reserve(tintGroupCount);
    skin.PieceTintColours.clear();
    for (size_t i = 0; i < tintGroupCount; ++i) {
        if (br.remaining() < 1) break;
        PlayerPieceTintColors group;
        br.ReadStringUTF(group.PieceType);
        const size_t colorCount = readListCount(br, 1);
        group.Colors.reserve(colorCount);
        for (size_t color = 0; color < colorCount; ++color) {
            if (br.remaining() < 1) break;
            std::string value;
            br.ReadStringUTF(value);
            skin.PieceTintColours.push_back(value);
            group.Colors.push_back(std::move(value));
        }
        skin.PieceTintColorRecords.push_back(std::move(group));
    }

    br.ReadBool(skin.PremiumSkin);
    br.ReadBool(skin.PersonaSkin);
    br.ReadBool(skin.PersonaCapeOnClassicSkin);
    br.ReadBool(skin.PrimaryUser);
    br.ReadBool(skin.OverrideAppearance);
    // 协议表到此结束：skin.Trusted 只作为对外字段保留，线上不读（多读一个字节会让
    // 后面的 Teacher/Host/SubClient/PlayerColor 整体错位）
}

void writeSkin(BinaryWriter& bw, const PlayerSkin& skin)
{
    bw.WriteStringUTF(skin.SkinID);
    bw.WriteStringUTF(skin.PlayFabID);
    bw.WriteStringUTF(skin.SkinResourcePatch);

    // 兼容视图回填：只有结构体为空时才用扁平字段，避免覆盖真实解析结果
    PlayerSkinImage skinImage = skin.SkinImage;
    if (skinImage.Width == 0 && skinImage.Height == 0 && skinImage.Data.empty()) {
        skinImage.Width = skin.SkinImageWidth;
        skinImage.Height = skin.SkinImageHeight;
        skinImage.Data = skin.SkinData;
    }
    writeSkinImage(bw, skinImage);

    bw.WriteInt32(static_cast<int32_t>(skin.Animations.size()));
    for (const auto& animation : skin.Animations) {
        writeSkinImage(bw, animation.SkinImage);
        bw.WriteInt32(animation.AnimationType);
        bw.WriteFloat(animation.AnimationFrames);
        bw.WriteFloat(animation.ExpressionType);
    }

    PlayerSkinImage capeImage = skin.CapeImage;
    if (capeImage.Width == 0 && capeImage.Height == 0 && capeImage.Data.empty()) {
        capeImage.Width = skin.CapeImageWidth;
        capeImage.Height = skin.CapeImageHeight;
        capeImage.Data.assign(skin.CapeData.begin(), skin.CapeData.end());
    }
    writeSkinImage(bw, capeImage);

    std::string geometryData = skin.GeometryData;
    if (geometryData.empty() && !skin.SkinGeometry.empty()) {
        geometryData.assign(skin.SkinGeometry.begin(), skin.SkinGeometry.end());
    }
    std::string geometryVersion = skin.GeometryDataVersion;
    if (geometryVersion.empty() && !skin.GeometryDataEngineVersion.empty()) {
        geometryVersion.assign(skin.GeometryDataEngineVersion.begin(), skin.GeometryDataEngineVersion.end());
    }
    bw.WriteStringUTF(geometryData);
    bw.WriteStringUTF(geometryVersion);
    bw.WriteStringUTF(skin.AnimationData);
    bw.WriteStringUTF(skin.CapeID);
    bw.WriteStringUTF(skin.FullID);
    bw.WriteStringUTF(skin.ArmSize);
    bw.WriteStringUTF(skin.SkinColour);

    bw.WriteInt32(static_cast<int32_t>(skin.PersonaPieceRecords.size()));
    for (const auto& piece : skin.PersonaPieceRecords) {
        bw.WriteStringUTF(piece.PieceID);
        bw.WriteStringUTF(piece.PieceType);
        bw.WriteStringUTF(piece.PackID);
        bw.WriteBool(piece.IsDefaultPiece);
        bw.WriteStringUTF(piece.ProductID);
    }

    bw.WriteInt32(static_cast<int32_t>(skin.PieceTintColorRecords.size()));
    for (const auto& group : skin.PieceTintColorRecords) {
        bw.WriteStringUTF(group.PieceType);
        bw.WriteInt32(static_cast<int32_t>(group.Colors.size()));
        for (const auto& color : group.Colors) bw.WriteStringUTF(color);
    }

    bw.WriteBool(skin.PremiumSkin);
    bw.WriteBool(skin.PersonaSkin);
    bw.WriteBool(skin.PersonaCapeOnClassicSkin);
    bw.WriteBool(skin.PrimaryUser);
    bw.WriteBool(skin.OverrideAppearance);
}

// ===== 读取 PlayerListEntry（Add 模式） =====
void readEntry(BinaryReader& br, PlayerListEntry& entry)
{
    // UUID (16 bytes)：Read() 越界返回 nullptr，必须判空（原写法会 memcpy(nullptr, ...)）
    const void* uuidData = br.Read(entry.UUID.size());
    if (uuidData) std::memcpy(entry.UUID.data(), uuidData, entry.UUID.size());

    // EntityUniqueID 是 zigzag64（协议 entity_unique_id: zigzag64），不是纯 LEB128；
    // 不解 zigzag 拿到的是 2 倍值，neolib 玩家表的 unique id 全部对不上。
    entry.EntityUniqueID = static_cast<int64_t>(br.ReadZigZag64());

    br.ReadStringUTF(entry.Username);
    br.ReadStringUTF(entry.XUID);
    br.ReadStringUTF(entry.PlatformChatID);

    // BuildPlatform (li32，小端)
    entry.BuildPlatform = br.ReadInt32();

    readSkin(br, entry.Skin);

    br.ReadBool(entry.Teacher);
    br.ReadBool(entry.Host);
    br.ReadBool(entry.SubClient);

    // player_color (li32)；Unknown 是兼容名，与它同值
    entry.PlayerColor = br.ReadInt32();
    entry.Unknown = entry.PlayerColor;
}

void writeEntry(BinaryWriter& bw, const PlayerListEntry& entry)
{
    bw.Write(entry.UUID.data(), entry.UUID.size());
    bw.WriteVarInt64(entry.EntityUniqueID);      // zigzag64，与读侧配对
    bw.WriteStringUTF(entry.Username);
    bw.WriteStringUTF(entry.XUID);
    bw.WriteStringUTF(entry.PlatformChatID);
    bw.WriteInt32(entry.BuildPlatform);
    writeSkin(bw, entry.Skin);
    bw.WriteBool(entry.Teacher);
    bw.WriteBool(entry.Host);
    bw.WriteBool(entry.SubClient);
    // 兼容名回填：只设了 Unknown 而没设 PlayerColor 时以 Unknown 为准
    const int32_t playerColor = entry.PlayerColor != 0 ? entry.PlayerColor : entry.Unknown;
    bw.WriteInt32(playerColor);
}

} // namespace

uint32_t PlayerListPacket::ID() const
{
    return IDPlayerList;
}

void PlayerListPacket::Deserializ(const std::vector<unsigned char>& pack)
{
    // 借用构造：pack 在本函数全程存活，避免每包一次 new[] + memcpy
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    // 1. 读取动作类型（协议 PlayerRecords.type: u8）
    ActionType = br.ReadUInt8();
    // 非法动作值：原实现抛异常（收包路径不允许抛），这里复位为 Add 并安全返回
    if (ActionType > PlayerListActionRemove) {
        Action = PlayerListPacketType::Add;
        ActionType = PlayerListActionAdd;
        Entries.clear();
        Verified.clear();
        return;
    }
    Action = static_cast<PlayerListPacketType>(ActionType);

    // 2. 读取条目数量（varint）
    const uint32_t entryCount = br.ReadVarUInt();
    Entries.clear();
    Verified.clear();
    // 计数来自网络：按**元素最小体量**夹紧，避免畸形包巨额 reserve() + 长循环。
    // Remove 条目固定 16 字节 UUID；Add 条目含 UUID(16)+ID(8)+5 个 string+Skin+bool，
    // 最小约 70 字节，这里取 48 作为保守下界（真实条目远大于此）。
    const size_t minEntryBytes = IsAddAction() ? 48 : 16;
    const size_t entryCap = br.remaining() / minEntryBytes;
    const size_t entryBound = (static_cast<size_t>(entryCount) < entryCap)
                            ? static_cast<size_t>(entryCount) : entryCap;
    Entries.reserve(entryBound);

    // 3. 根据动作类型读取条目
    if (IsAddAction()) {
        // Add 模式：完整的玩家信息
        for (size_t i = 0; i < entryBound; i++) {
            if (br.remaining() < 48) break;   // 截断包：丢弃半成品条目
            PlayerListEntry entry;
            readEntry(br, entry);
            Entries.push_back(std::move(entry));
        }

        // verified：协议在 records 之后另起一个 records_count 长度的 bool 数组。
        // 同样按剩余字节夹紧（每个 bool 占 1 字节）。
        const size_t verifiedBound = (static_cast<size_t>(entryCount) < br.remaining())
                                   ? static_cast<size_t>(entryCount) : br.remaining();
        Verified.reserve(verifiedBound);
        for (size_t i = 0; i < verifiedBound; i++) {
            bool verified = false;
            br.ReadBool(verified);
            Verified.push_back(verified);
        }
    }
    else {
        // Remove 模式：仅读取 UUID
        for (size_t i = 0; i < entryBound; i++) {
            if (br.remaining() < 16) break;
            PlayerListEntry entry;
            const void* uuidData = br.Read(entry.UUID.size());
            if (uuidData) std::memcpy(entry.UUID.data(), uuidData, entry.UUID.size());
            Entries.push_back(std::move(entry));
        }
    }
}

std::vector<unsigned char> PlayerListPacket::Serializ()
{
    // 本工程从不发送 PlayerList（只 Deserializ 服务端来的包），保留下面的实现
    // 仅为「万一将来发送」时不产生畸形帧。Add 分支（皮肤 + verified 布尔数组）
    // 按 1.21.120 协议补齐。
    BinaryWriter bw(1024);

    uint8_t actionValue = ActionType;
    if (actionValue == PlayerListActionAdd && Action == PlayerListPacketType::Remove) {
        actionValue = PlayerListActionRemove;
    }
    // 非法动作值：原实现抛异常，这里安全返回空帧
    if (actionValue > PlayerListActionRemove) {
        return std::vector<unsigned char>();
    }
    Action = static_cast<PlayerListPacketType>(actionValue);
    ActionType = actionValue;

    // 与所有其他包的 Serializ 一致：先写包 ID（varuint32）。
    // 原实现从 ActionType 起笔，整帧缺头部 —— 一旦被发送，服务端会把
    // action_type 当成包 ID 解析，直接 bad_packet。
    bw.WriteVarUInt32(ID());
    // player_list.go: io.Uint8(ActionType) switch{ Add/Remove: FuncIOSlice(Entries) }
    bw.WriteUInt8(actionValue);
    bw.WriteVarUInt(static_cast<uint32_t>(Entries.size()));

    if (Action == PlayerListPacketType::Add) {
        for (const auto& entry : Entries) writeEntry(bw, entry);
        for (size_t i = 0; i < Entries.size(); ++i) {
            bw.WriteBool(i < Verified.size() ? Verified[i] : false);
        }
    }
    else {
        for (const auto& entry : Entries) {
            bw.Write(entry.UUID.data(), entry.UUID.size());
        }
    }

    return bw.vect();
}

std::vector<std::string> PlayerListPacket::GetPlayerNames() const
{
    std::vector<std::string> names;
    names.reserve(Entries.size());
    for (const auto& entry : Entries) {
        names.push_back(entry.Username);
    }
    return names;
}
