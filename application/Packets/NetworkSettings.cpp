#include "NetworkSettings.h"
#include "Logger.h"

uint32_t NetworkSettings::ID() const
{
    return IDNetworkSettings;
}

void NetworkSettings::Deserializ(const std::vector<unsigned char>& pack)
{
    LOG(LOG_NETWORK, "[NetworkSettings] Deserializing network settings, size: ", pack.size());
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);
    // network_settings.go：Uint16, Uint16, Bool, Uint8, Float32
    CompressionThreshold = br.ReadUInt16();
    CompressionAlgorithm = br.ReadUInt16();
    br.ReadBool(ClientThrottle);
    ClientThrottleThreshold = br.ReadUInt8();
    // 原写成 (float)ReadUInt32：把 IEEE754 位模式当整数再转 float，
    // 1.0f 的位模式 0x3F800000 会被读成 1065353216.0f。
    ClientThrottleScalar = br.ReadFloat();
    LOG(LOG_NETWORK, "[NetworkSettings] CompressionThreshold: ", CompressionThreshold);
    LOG(LOG_NETWORK, "[NetworkSettings] CompressionAlgorithm: ", CompressionAlgorithm);
    LOG(LOG_NETWORK, "[NetworkSettings] ClientThrottle: ", (int)ClientThrottle);
    LOG(LOG_NETWORK, "[NetworkSettings] ClientThrottleThreshold: ", (int)ClientThrottleThreshold);
    LOG(LOG_NETWORK, "[NetworkSettings] ClientThrottleScalar: ", ClientThrottleScalar);
}
