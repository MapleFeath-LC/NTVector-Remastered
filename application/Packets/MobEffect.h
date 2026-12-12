#pragma once
#include "PacketBase.h"
#include <string>

// 线格式（gophertunnel packet/mob_effect.go）：Varuint64(EntityRuntimeID)；
// Uint8(Operation) <- 1=add 2=modify 3=remove；Varint32(EffectType) <- zigzag32；
// Varint32(Amplifier) <- zigzag32，可为负（反向效果）；Bool(Particles)；
// Varint32(Duration) <- zigzag32，单位 tick；Varuint64(Tick)。
class MobEffect : public PacketBase {
public:
    uint32_t ID() const override { return IDMobEffect; }
    void Deserializ(const std::vector<unsigned char>& pack) override;
    std::vector<unsigned char> Serializ() override;

    static constexpr uint8_t OperationAdd = 1;
    static constexpr uint8_t OperationModify = 2;
    static constexpr uint8_t OperationRemove = 3;

    uint64_t EntityRuntimeID = 0;
    uint8_t  Operation = 0;
    int32_t  EffectType = 0;
    int32_t  Amplifier = 0;
    bool     Particles = false;
    int32_t  Duration = 0;
    uint64_t Tick = 0;
};
