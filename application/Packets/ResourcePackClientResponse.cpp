#include "ResourcePackClientResponse.h"

uint32_t ResourcePackClientResponse::ID() const
{
    return IDResourcePackClientResponse;
}

std::vector<unsigned char> ResourcePackClientResponse::Serializ()
{
	BinaryWriter Write(4);
	Write.WriteVarUInt32(ID());
	Write.WriteUInt8(Response);
	// resourcepackids 协议类型 = array{countType: li16, type: string}
	//（tools/minecraft-data_1.21.120_protocol.json 的 ResourcePackIds）。
	// 每个 pack id 是**带 varint 长度前缀的字符串**，不是裸字节：原实现按裸字节写，
	// 列表非空时服务端会把 id 的首字节当长度/下一字段，整包错位。
	Write.WriteUInt16((unsigned short)PacksToDownload.size());
	for (size_t i = 0;i < PacksToDownload.size();i++) {
		Write.WriteStringUTF(PacksToDownload[i]);
	}
	return Write.vect();
}
