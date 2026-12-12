import struct
from dataclasses import dataclass
from io import BytesIO
from tooldelta.constants.packets import PacketIDS
from tooldelta.mc_bytes_packet.base_bytes_packet import BaseBytesPacket


STRUCTURE_TEMPLATE_RESPONSE_EXPORT = 1
STRUCTURE_TEMPLATE_RESPONSE_QUERY = 2
STRUCTURE_TEMPLATE_RESPONSE_IMPORT = 3


@dataclass
class StructureTemplateDataResponse(BaseBytesPacket):
    StructureName: str = ""
    Success: bool = False
    ResponseType: int = 0
    StructureTemplate: bytes = b""

    def name(self) -> str:
        return "StructureTemplateDataResponse"

    def custom_packet_id(self) -> int:
        return 3

    def real_packet_id(self) -> int:
        return PacketIDS.IDStructureTemplateDataResponse

    def encode(self) -> bytes:
        raise NotImplementedError(
            "Encode packet.StructureTemplateDataResponse is not support"
        )

    def decode(self, bs: bytes):
        bytes_length = len(bs)
        # 2(名字长度) + 名字 + 1(Success) + 1(ResponseType) 是头部最小体量。
        if bytes_length < 4:
            raise ValueError(
                f"StructureTemplateDataResponse: payload too short ({bytes_length} bytes)"
            )
        reader = BytesIO(bs)

        # 长度是**有符号**小端 int16：负数会让 BytesIO.read(负数) 一路读到剩余全部
        # 字节（等于把载荷当名字），而且后面结构模板数据也会被读空。
        string_length = struct.unpack("<h", reader.read(2))[0]
        if string_length < 0 or string_length > bytes_length - 4:
            raise ValueError(
                f"StructureTemplateDataResponse: invalid name length {string_length}"
            )
        self.StructureName = reader.read(string_length).decode(encoding="utf-8",errors="ignore")

        self.Success = bool(reader.read(1)[0])
        self.ResponseType = reader.read(1)[0]
        self.StructureTemplate = reader.read(bytes_length - reader.seek(0, 1))
