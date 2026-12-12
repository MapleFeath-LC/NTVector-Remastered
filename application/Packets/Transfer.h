#pragma once
#include "PacketBase.h"

// Transfer（ID 85，服务端 -> 客户端）：要求客户端断开当前服务器并转到
// server_address:port。本地联机房主用它把登录成功的客人转到外部服务器。
// 线格式（minecraft-data 1.21.120）：String(server_address) + lu16(port) + bool(reload_world)
class Transfer :
    public PacketBase
{
public:
	uint32_t ID() const override;
	std::vector<unsigned char> Serializ() override;
	void Deserializ(const std::vector<unsigned char>& pack) override;

	std::string ServerAddress;
	uint16_t Port = 0;
	bool ReloadWorld = false;
};
