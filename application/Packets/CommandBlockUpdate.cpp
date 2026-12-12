#include "CommandBlockUpdate.h"
#include "ProtocolRead.h"    // pkt_io::ReadBlockPos
#include "ProtocolWrite.h"   // pkt_io::WriteBlockPos

// BlockPos 的线格式读写已收敛到 Packets/ProtocolRead.h 与
// Packets/ProtocolWrite.h 的 pkt_io::ReadBlockPos / pkt_io::WriteBlockPos。

uint32_t CommandBlockUpdate::ID() const
{
    return IDCommandBlockUpdate;
}

void CommandBlockUpdate::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    // 1. 读取 Block 标志
    br.ReadBool(Block);

    if (Block) {
        // 物理命令方块
        // 2. 读取 Position (UBlockPos)
        Position = pkt_io::ReadBlockPos(br);

        // 3. 读取 Mode (varuint32)
        br.ReadVarUInt32(Mode);

        // 4. 读取 NeedsRedstone (bool)
        br.ReadBool(NeedsRedstone);

        // 5. 读取 Conditional (bool)
        br.ReadBool(Conditional);
    }
    else {
        // 矿车中的命令方块
        // 2. 读取 MinecartEntityRuntimeID (varuint64)
        MinecartEntityRuntimeID = br.ReadVarUInt64();
    }

    // 6. 读取 Command (string)
    Command = br.ReadString();

    // 7. 读取 LastOutput (string)
    LastOutput = br.ReadString();

    // 8. 读取 Name (string)
    Name = br.ReadString();

    // 8.5. 读取 FilteredName (string) - 1.21.120 协议字段
    FilteredName = br.ReadString();

    // 9. 读取 ShouldTrackOutput (bool)
    br.ReadBool(ShouldTrackOutput);

    // 10. 读取 TickDelay (uint32, 网易版)
    TickDelay = br.ReadUInt32();

    // 11. 读取 ExecuteOnFirstTick (bool)
    br.ReadBool(ExecuteOnFirstTick);
}

std::vector<unsigned char> CommandBlockUpdate::Serializ()
{
    BinaryWriter bw(256);

    // 写入数据包ID - 必须用 VarUInt 编码，不是 UInt8
    bw.WriteVarUInt32(ID());
    // 1. 写入 Block 标志
    bw.WriteBool(Block);

    if (Block) {
        // 物理命令方块
        // 2. 写入 Position (UBlockPos)
        pkt_io::WriteBlockPos(bw, Position);

        // 3. 写入 Mode (varuint32)
        bw.WriteVarUInt32(Mode);

        // 4. 写入 NeedsRedstone (bool)
        bw.WriteBool(NeedsRedstone);

        // 5. 写入 Conditional (bool)
        bw.WriteBool(Conditional);
    }
    else {
        // 矿车中的命令方块
        // 2. 写入 MinecartEntityRuntimeID (varuint64)
        bw.WriteVarUInt64(MinecartEntityRuntimeID);
    }

    // 6. 写入 Command (string)
    bw.WriteStringUTF(Command);

    // 7. 写入 LastOutput (string)
    bw.WriteStringUTF(LastOutput);

    // 8. 写入 Name (string)
    bw.WriteStringUTF(Name);

    // 8.5. 写入 FilteredName (string) - 1.21.120 协议必需字段，缺失会导致服务端解析错位被踢
    bw.WriteStringUTF(FilteredName);

    // 9. 写入 ShouldTrackOutput (bool)
    bw.WriteBool(ShouldTrackOutput);

    // 10. 写入 TickDelay (uint32, 网易版)
    bw.WriteUInt32(TickDelay);

    // 11. 写入 ExecuteOnFirstTick (bool)
    bw.WriteBool(ExecuteOnFirstTick);

    return bw.vect();
}
