#include "Respawn.h"

uint32_t Respawn::ID() const
{
    return IDRespawn;
}

void Respawn::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    // respawn.go：io.Vec3(Position) io.Uint8(State) io.Varuint64(EntityRuntimeID)
    Position = br.ReadVec3();
    State = br.ReadUInt8();
    // 用 BinaryReader 自带的 avail 有界实现（原为文件内静态助手，
    // 走的是不带 avail 的 varint_to_uint —— 截断包会越界读）
    EntityRuntimeID = br.ReadVarUInt64();
}

std::vector<unsigned char> Respawn::Serializ()
{
    BinaryWriter bw(32);

    bw.WriteVarUInt32(ID());
    bw.WriteVec3(Position);
    bw.WriteUInt8(State);
    bw.WriteVarUInt64(EntityRuntimeID);

    return bw.vect();
}

const char* Respawn::GetStateString() const
{
    switch (State) {
    case RespawnStateSearchingForSpawn:
        return "SearchingForSpawn";
    case RespawnStateReadyToSpawn:
        return "ReadyToSpawn";
    case RespawnStateClientReadyToSpawn:
        return "ClientReadyToSpawn";
    default:
        return "Unknown";
    }
}
