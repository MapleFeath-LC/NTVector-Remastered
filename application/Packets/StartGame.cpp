#include "StartGame.h"
#include "ProtocolRead.h"
#include "Logger.h"

uint32_t StartGame::ID() const
{
    return IDStartGame;
}

void StartGame::Deserializ(const std::vector<unsigned char>& pack)
{
    LOG(LOG_SERVER, "[StartGame] Deserializing start game packet, size: ", pack.size());
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    // ⚠️ playerEntityID 必须按**原始 LEB128**读：逆 zigzag 由 CallbackManager::onStartGame
    // 的 `~sg.playerEntityID >> 1` 完成。改成 ReadZigZag64 会**二次反解**
    //（-154618402743 -> 77309201371），该值经 NeoSetLocalPlayerIds 注册为客户端自己的
    // 唯一 ID -> 服务端判「违规」踢出。
    playerEntityID = br.ReadVarInt64();
    EntityRuntimeID = br.ReadVarInt64();
	// player_gamemode 在协议里是 GameMode = mapper{type: zigzag32}
	//（tools/minecraft-data_1.21.120_protocol.json: GameMode / packet_start_game），
	// 必须解 zigzag；只做 LEB128 累加会把 creative(1) 读成 2、spectator(6) 读成 12。
	gamemode = pkt_io::ReadZigZag32(br);
	PlayerPosition = br.ReadVec3();
	Pitch = br.ReadFloat();
	Yaw = br.ReadFloat();
    LOG(LOG_INFO, "[StartGame] Player Entity ID: ", playerEntityID);
}
