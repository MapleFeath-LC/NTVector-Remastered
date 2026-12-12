import struct
from dataclasses import dataclass
from io import BytesIO
from tooldelta.constants.packets import PacketIDS
from tooldelta.mc_bytes_packet.base_bytes_packet import BaseBytesPacket


@dataclass
class LevelChunk(BaseBytesPacket):
    Dimension: int = 0
    ChunkPosX: int = 0
    ChunkPosZ: int = 0
    HighestSubChunkIndex: int = 0
    CacheEnabled: bool = False

    def name(self) -> str:
        return "LevelChunk"

    def custom_packet_id(self) -> int:
        return 0

    def real_packet_id(self) -> int:
        return PacketIDS.IDLevelChunk

    def encode(self) -> bytes:
        raise NotImplementedError("Encode packet.LevelChunk is not support")

    def decode(self, bs: bytes):
        # 固定头部 1+8+1+1 = 11 字节。原实现直接 read(1)[0]/unpack(read(8))：
        # 截断包抛 IndexError / struct.error（被 bootstrap 静默吞掉），且前面的
        # 字段已经写入，留下「半截状态」。这里先整体校验长度。
        if len(bs) < 11:
            raise ValueError(
                f"LevelChunk: payload too short ({len(bs)} bytes, need 11)"
            )
        reader = BytesIO(bs)
        self.Dimension = reader.read(1)[0]
        self.ChunkPosX, self.ChunkPosZ = struct.unpack("<ii", reader.read(8))
        self.HighestSubChunkIndex = reader.read(1)[0]
        self.CacheEnabled = bool(reader.read(1)[0])
