import struct

from dataclasses import dataclass, field
from io import BytesIO
from tooldelta.constants.packets import PacketIDS
from tooldelta.mc_bytes_packet.base_bytes_packet import BaseBytesPacket


@dataclass
class SubChunkRequest(BaseBytesPacket):
    Dimension: int = 0
    SubChunkPosX: int = 0
    SubChunkPosY: int = 0
    SubChunkPosZ: int = 0
    Offsets: list[tuple[int, int, int]] = field(default_factory=lambda: [])

    def name(self) -> str:
        return "SubChunkRequest"

    def custom_packet_id(self) -> int:
        return 2

    def real_packet_id(self) -> int:
        # 本类构造/解析的是 SubChunkRequest(175) 的字节包，不是 SubChunk(174)。
        # pool.py / BytesPacketIDs 也按 175 注册本类；返回 174 会让字节包监听
        # 与构造整体错位（发出去的是 174，监听到的却是另一类包）。
        return PacketIDS.IDSubChunkRequest

    def encode(self) -> bytes:
        writer = BytesIO()
        writer.write(self.Dimension.to_bytes(length=1, byteorder="little"))
        writer.write(
            struct.pack(
                "<ihiH",
                self.SubChunkPosX,
                self.SubChunkPosY,
                self.SubChunkPosZ,
                len(self.Offsets),
            )
        )
        for i in self.Offsets:
            writer.write(struct.pack("<bbb", i[0], i[1], i[2]))
        return writer.getvalue()

    def decode(self, bs: bytes):
        raise NotImplementedError("Decode packet.SubChunkRequest is not support")
