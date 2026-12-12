#pragma once
#include "PacketBase.h"
class RequestAbility :
    public PacketBase
{
public:
    virtual uint32_t ID() const override
    {
        return IDRequestAbility;
    }
    virtual std::vector<unsigned char> Serializ() override
    {
        // 线格式（packet_request_ability）：ability = zigzag32（0=build 1=mine
        // 2=doors_and_switches ... 18=ability_count）；value_type = u8（1=bool 2=float）；
        // bool_value = bool；float_val = lf32。共 7 字节起，缺字段会被判 bad_packet。
        BinaryWriter writer(16);
        writer.WriteVarUInt32(ID());
        writer.WriteVarInt(ability);        // zigzag32
        writer.WriteUInt8(valueType);       // 1=bool, 2=float
        writer.WriteBool(boolValue);
        writer.WriteFloat(floatValue);
        return writer.vect();
    }
    int ability = 0;
    uint8_t valueType = 1;
    bool boolValue = false;
    float floatValue = 0.0f;
};

