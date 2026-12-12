#include "AddPlayer.h"
#include "AddPlayerTail.h"

uint32_t AddPlayer::ID() const
{
    return IDAddPlayer;
}

// 线格式（packet_add_player）：uuid(16B) -> username(string) -> runtime_id(varint64)
// -> platform_chat_id(string) -> position/velocity(vec3f) -> pitch/yaw/head_yaw(lf32)
// -> held_item(Item) -> gamemode(zigzag32)。onAddPlayer 消费 EntityRuntimeID /
// PlatformChatID / Position / Pitch / Yaw，字段序须与成员一一对应。
void AddPlayer::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    // Read() 越界时返回 nullptr；原写法 std::string((char*)nullptr, 16) 是未定义行为。
    const void* rawUuid = br.Read(16);
    if (rawUuid != nullptr) {
        uuid.assign((const char*)rawUuid, 16);
    }

    userName = br.ReadString();
    EntityRuntimeID = br.ReadVarUInt64();          // runtime_id: varint64（纯 LEB128）
    PlatformChatID = br.ReadString();
    Position = br.ReadVec3();
    Velocity = br.ReadVec3();
    Pitch = br.ReadFloat();
    Yaw = br.ReadFloat();
    HeadYaw = br.ReadFloat();
    br.ReadItemInstance(HeldItem);
    GameType = (int)br.ReadZigZag32();             // gamemode: GameMode = mapper<zigzag32>

    // ---- 网易扩展尾部：DeviceID / BuildPlatform ----
    // 中间隔着 EntityMetadata / EntityProperties / AbilityData / EntityLinks 四段变长结构，
    // 必须逐字段跨过才能读到包尾（契约与逐字段定义见 AddPlayerTail.h）。
    // 截断包会让 Parse 返回 false —— 此时保持成员默认值，绝不拿半截数据当结果。
    {
        SubChunkClient::Reader tail(br.data() + br.m_pointer, br.remaining());
        (void)add_player_tail::Parse(tail, DeviceID, BuildPlatform);
    }
}

// 本包是服务端 -> 客户端，客户端不会发送它。这里给出实现只是为了补齐虚表
// （声明了 override 却没有定义会直接 LNK2001，2.txt 里失败的就是这两个符号）。
std::vector<unsigned char> AddPlayer::Serializ()
{
    BinaryWriter bw(256);
    bw.WriteVarUInt32(ID());
    bw.Write(uuid.data(), uuid.size() < 16 ? uuid.size() : (size_t)16);
    bw.WriteStringUTF(userName);
    bw.WriteVarUInt64(EntityRuntimeID);           // varint64（纯 LEB128），与读侧配对
    bw.WriteStringUTF(PlatformChatID);
    bw.WriteVec3(Position);
    bw.WriteVec3(Velocity);
    bw.WriteFloat(Pitch);
    bw.WriteFloat(Yaw);
    bw.WriteFloat(HeadYaw);
    bw.WriteItemInstance(HeldItem);
    bw.WriteVarInt(GameType);                      // zigzag32，与读侧配对
    // ⚠ 包尾的网易字段（metadata / properties / ability / links / DeviceID / BuildPlatform）
    // **不在此回写**：本工程不发送该包，且成员里也没有保存这四段变长结构，硬写空结构会
    // 制造「能原样往返」的假象。读侧才是唯一被消费的路径（见 Deserializ）。
    return bw.vect();
}
