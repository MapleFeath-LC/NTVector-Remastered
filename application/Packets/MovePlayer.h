#pragma once
#include "PacketBase.h"

// MovePlayer 的 mode 字段取值。
// 两处独立来源一致（不是手写字面量）：
//   tools/minecraft-data_1.21.120_protocol.json  packet_move_player.fields[5]
//       = mapper<u8> {"0":"normal","1":"reset","2":"teleport","3":"rotation"}
//   flowers-for-machines core/minecraft/protocol/packet/move_player.go  MoveMode*
constexpr unsigned char MoveModeNormal = 0;
constexpr unsigned char MoveModeReset = 1;
constexpr unsigned char MoveModeTeleport = 2;   // 服务端发起的传送：客户端必须回 PlayerAuthInput{handled_teleport}
constexpr unsigned char MoveModeRotation = 3;

class MovePlayer : public PacketBase
{
public:
    virtual uint32_t ID() const override
    {
        return IDMovePlayer;
    }
    virtual std::vector<unsigned char> Serializ() override
    {
        BinaryWriter bw(256);
        bw.WriteVarUInt32(ID());
        // ⚠ runtime_entity_id 出站必须用 WriteVarUInt64（纯 LEB128），**不是** WriteVarInt64。
        //   判据：Packets/ 下写 EntityRuntimeID 的 9 处里 8 处都是 WriteVarUInt64
        //   （AddPlayer / Emote / InteractionPackets ×2 / MobEffect / PlayerAction /
        //   Respawn / SetLocalPlayerAsInitialised），本文件是唯一例外。入站一律 ReadVarInt64
        //   （纯 LEB128 解码），故「同读同写」自洽；出站再写 zigzag 就打破自洽 ⇒ 服务端解出的
        //   id 对不上、传送包被丢弃 ⇒ engine.move()/add_head_* 静默失效（看起来发了但没动）。
        //   改动前 tools/packet_wire_test.sh 的 [5] 组会钉死新字节序列。
        bw.WriteVarUInt64(EntityRuntimeID);
        bw.WriteFloat(Position.x);
        bw.WriteFloat(Position.y);
        bw.WriteFloat(Position.z);
        bw.WriteFloat(Pitch);
        bw.WriteFloat(Yaw);
        bw.WriteFloat(HeadYaw);
        bw.WriteUInt8(Mode);                        // 取值见文件头 MoveMode*
        bw.WriteBool(OnGround);
        // 同上：id 类字段一律按 64 位无符号 varint 写。原实现 static_cast<unsigned>
        // 把 >2^32 的 runtime id 截断成另一个实体（骑乘/载具包会指向错误对象）；
        // varint 与 varint64 都是 LEB128，<2^32 的既有值线上字节不变。
        bw.WriteVarUInt64(static_cast<uint64_t>(RiddenRuntimeID));
        if (Mode == MoveModeTeleport) {              // teleport 附加字段 (1.21.120)
            bw.WriteInt32(Cause);                   // teleport cause (li32)
            bw.WriteInt32(SourceEntityType);        // LegacyEntityType (li32)
        }
        // Tick 保持与 PlayerAuthInput::Serializ 同一编码（zigzag），**不在本轮改动**：
        // 两个包写的是同一个语义字段，改一个就要同时改另一个，且入站没有对应字段可交叉验证。
        bw.WriteVarInt64(Tick);
        return bw.vect();
    }
    virtual void Deserializ(const std::vector<unsigned char>& pack) override
    {
        BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
        EntityRuntimeID = br.ReadVarInt64();  // varint64，与 StartGame::EntityRuntimeID 保持一致，避免大 ID 比较失败
        Position = br.ReadVec3();
        Pitch = br.ReadFloat();
        Yaw = br.ReadFloat();
        HeadYaw = br.ReadFloat();
        // mode 紧跟在 head_yaw 之后（u8）。**必须解析**：只有 mode==teleport 才能判出
        // 「这是服务端发起的传送」，而服务端传送要求客户端回
        // PlayerAuthInput{InputFlagHandledTeleport}，否则服务端会忽略后续所有 PlayerAuthInput
        // （FFM game_control/resources_control/packet_handler.go:33-45 的原话）。
        // 改造前本函数不解析 mode，只能靠「位移 > 10 格」猜传送 —— 近距离传送（含出生点
        // 离死亡点不到 10 格的普通重生）会被漏掉。
        Mode = br.ReadUInt8();
        // on_ground 紧跟在 mode 之后（bool）。字段序取自
        //   tools/minecraft-data_1.21.120_protocol.json  packet_move_player.fields
        // ⚠ 必须先判「真的还有字节」再读：BinaryReader 越界**不抛异常**——
        //   而 pos_gravity 打开时那等于凭空告诉服务端「我在空中」=> 机器人莫名下坠。
// （完整说明见 _comment_backup 同名文件）
        if (br.remaining() >= 1) {
            br.ReadBool(OnGround);
        }
        // 其余尾部字段（ridden_runtime_id / mode==teleport 时的 cause+source_entity_type / tick）
        // 本工程不使用，**刻意不解析**：多解一个不消费的字段就多一份错位风险。
    }
    __int64 EntityRuntimeID = 0;
    Vec3 Position = {};
    float Pitch = 0;
    float Yaw = 0;
    float HeadYaw = 0;
    // 1.21.120 新增字段
    unsigned char Mode = 0;          // 取值见文件头 MoveMode*（0 normal / 1 reset / 2 teleport / 3 rotation）
    bool OnGround = true;
    __int64 RiddenRuntimeID = 0;
    int Cause = 0;                   // teleport cause: 0 unknown 1 projectile 2 chorus_fruit 3 command 4 behavior
    int SourceEntityType = 0;        // LegacyEntityType (li32), 0 = none
    __int64 Tick = 0;
};

