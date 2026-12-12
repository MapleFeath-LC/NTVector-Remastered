import struct
import numpy

from dataclasses import dataclass, field
from io import BytesIO
from tooldelta.constants.packets import PacketIDS
from tooldelta.mc_bytes_packet.base_bytes_packet import BaseBytesPacket

SUB_CHUNK_RESULT_SUCCESS = 1
SUB_CHUNK_RESULT_CHUNK_NOT_FOUND = 2
SUB_CHUNK_RESULT_INVALID_DIMENSION = 3
SUB_CHUNK_RESULT_PLAYER_NOT_FOUND = 4
SUB_CHUNK_RESULT_INDEX_OUT_OF_BOUNDS = 5
SUB_CHUNK_RESULT_SUCCESS_ALL_AIR = 6


@dataclass
class SubChunkEntry:
    Result: int = 0
    SubChunkPosX: int = 0
    SubChunkPosY: int = 0
    SubChunkPosZ: int = 0
    NBTData: numpy.ndarray = field(
        default_factory=lambda: numpy.array([], dtype=numpy.uint8)
    )
    BlobHash: int = 0

    def decode(self, reader: BytesIO):
        # 每条固定头部 = 1(Result) + 10(坐标) + 4(长度) + 8(hash) = 23 字节，
        # 外加 NBT 载荷。原先逐段 read 后立即 [0]/unpack：截断包抛 IndexError /
        # struct.error，且前面字段已写入；numpy.frombuffer 对短读也会拒绝。
        head = reader.read(11)
        if len(head) < 11:
            raise ValueError("SubChunkEntry: truncated header")
        self.Result = head[0]
        self.SubChunkPosX, self.SubChunkPosY, self.SubChunkPosZ = struct.unpack(
            "<ihi", head[1:]
        )
        raw_len = reader.read(4)
        if len(raw_len) < 4:
            raise ValueError("SubChunkEntry: truncated payload length")
        nbt_len = struct.unpack("<I", raw_len)[0]
        payload = reader.read(nbt_len)
        if len(payload) != nbt_len:
            raise ValueError("SubChunkEntry: truncated NBT payload")
        self.NBTData = numpy.frombuffer(payload, dtype=numpy.uint8)
        raw_hash = reader.read(8)
        if len(raw_hash) < 8:
            raise ValueError("SubChunkEntry: truncated blob hash")
        self.BlobHash = struct.unpack("<Q", raw_hash)[0]


@dataclass
class SubChunk(BaseBytesPacket):
    Dimension: int = 0
    Entries: list[SubChunkEntry] = field(default_factory=lambda: [])
    CacheEnabled: bool = False

    def name(self) -> str:
        return "SubChunk"

    def custom_packet_id(self) -> int:
        return 0

    def real_packet_id(self) -> int:
        return PacketIDS.IDSubChunk

    def encode(self) -> bytes:
        raise NotImplementedError("Encode packet.SubChunk is not support")

    def decode(self, bs: bytes):
        # 1(Dimension) + 2(条数) + 条数×条目 + 1(CacheEnabled)。
        if len(bs) < 4:
            raise ValueError(f"SubChunk: payload too short ({len(bs)} bytes)")
        reader = BytesIO(bs)
        self.Dimension = reader.read(1)[0]
        count = struct.unpack("<H", reader.read(2))[0]
        # 每条至少 23 字节（见 SubChunkEntry.decode），据此夹紧条数：畸形 count
        # 不应让循环空转上万次再逐条抛错。
        max_entries = (len(bs) - 4) // 23
        if count > max_entries:
            raise ValueError(
                f"SubChunk: entry count {count} exceeds payload capacity {max_entries}"
            )
        for _ in range(count):
            s = SubChunkEntry()
            s.decode(reader)
            self.Entries.append(s)
        self.CacheEnabled = bool(reader.read(1)[0])
