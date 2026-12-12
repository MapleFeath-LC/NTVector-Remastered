#pragma once
#include "PacketBase.h"
constexpr uint16_t CompressionAlgorithmZlib = 0;
constexpr uint16_t CompressionAlgorithmZlibStream = 2;
constexpr uint16_t CompressionAlgorithmSnappy = 1;
constexpr uint16_t CompressionAlgorithmNone = 0xffff;
class NetworkSettings :
    public PacketBase
{
public:
	uint32_t ID() const override;
	void Deserializ(const std::vector<unsigned char>& pack) override;
	uint16_t CompressionThreshold = 0;
	uint16_t CompressionAlgorithm = 0;
	bool ClientThrottle = false;
	uint8_t ClientThrottleThreshold = 0;
	float ClientThrottleScalar = 0;
};

