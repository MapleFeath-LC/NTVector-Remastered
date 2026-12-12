#pragma once
#include "PacketBase.h"
#include "ProtocolRead.h"
#include "ProtocolWrite.h"
#include <cstdint>
#include <vector>

// LecternUpdate(125)：讲台更新（客户端 -> 服务端）。
//
// ⚠ page/page_count 在前、position 在后 —— 与 LecternUpdate 的字段声明顺序**相反**
//   （大量包类都是「先位置后数据」，此处不是）。照字段声明顺序写会整包错位。
class LecternUpdate : public PacketBase
{
public:
    uint32_t ID() const override;
    std::vector<unsigned char> Serializ() override;

    uint8_t  Page      = 0;
    uint8_t  PageCount = 0;
    BlockPos Position{0, 0, 0};
};
