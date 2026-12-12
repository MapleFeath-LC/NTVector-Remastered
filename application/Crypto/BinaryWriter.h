#pragma once
#ifndef DYNAMIC_BUFFER_H
#define DYNAMIC_BUFFER_H

#include "platform/PlatformCompat.h"
#include <vector>
#include <cstddef> // for size_t
#include <cstdint> // for uint8_t
#include <algorithm> // for std::reverse
#include <unordered_map>
#include <string>

struct Vec3 {
    float x = 0;
    float y = 0;
    float z = 0;
};
struct Vec2 {
    float x = 0;
    float y = 0;
};
struct Vec3d {
    int x = 0;
    int y = 0;
    int z = 0;
};

// 物品堆栈结构
// ⚠ **本工程有两套「物品」模型，含义不同，不要混用**：
//   1) 这里这套 `ItemStack` / `ItemInstance`（Go 兼容布局，NBT 被拆成
//      unordered_map<string,string>）—— 只服务于 **AddPlayer(0x0c) 的 HeldItem 字段**
//      （AddPlayer.cpp 的读写），别处一律不要用；
//   2) `Packets/InventoryContent.h` 的 `SlotItem`（协议正确布局：NBT 原样放在
//      `Extra` 字节里 + `HasStackID/StackID` 网络身份 + 三态判空）—— 容器/背包/
//      物品事务全走这套。
// 混用的后果很具体：本工程的带自定义名/附魔的 NBT 只能靠 `Extra` 原样透传，
// 走这里这套 map 模型会把 NBT 结构压平，物品就「名字丢了」。新增包时先看这条注释。
struct ItemStack {
    int32_t NetworkID = 0;           // 物品网络ID
    uint16_t Count = 0;              // 数量
    uint32_t MetadataValue = 0;      // 数据值/耐久值
    int32_t BlockRuntimeID = 0;      // 方块运行时ID

    // NBT数据（使用字符串到 Variant 的映射）
    std::unordered_map<std::string, std::string> NBTData;

    // 交互属性
    std::vector<std::string> CanBePlacedOn;  // 可以放置在该方块上
    std::vector<std::string> CanBreak;       // 能够破坏的方块

    // 默认构造函数
    ItemStack() = default;

    // 判断是否是空气物品
    bool IsAir() const {
        return NetworkID == 0 || NetworkID == -1;
    }
};

// 物品实例结构
struct ItemInstance {
    ItemStack Stack;
    int32_t StackNetworkID = 0;      // 堆栈网络ID（仅用于同步）
    bool HasNetworkID = false;       // 是否含有网络ID

    // 默认构造函数
    ItemInstance() = default;

    // 判断是否是空气物品
    bool IsAir() const {
        return Stack.IsAir();
    }
};




class BinaryWriter {
public:
    // 构造函数，默认初始容量为256字节
    explicit BinaryWriter(size_t initialCapacity = 256);

    // 析构函数
    ~BinaryWriter();

    // 禁止拷贝构造和拷贝赋值
    BinaryWriter(const BinaryWriter&) = delete;
    BinaryWriter& operator=(const BinaryWriter&) = delete;

    // 移动构造函数
    BinaryWriter(BinaryWriter&& other) noexcept;

    // 移动赋值运算符
    BinaryWriter& operator=(BinaryWriter&& other) noexcept;


    // 写入数据到buffer
    void Write(const void* data, size_t size);
    void WriteInt32(int data);
    void WriteUInt32(unsigned int data);
    void WriteInt64(long long data);
    void WriteInt16(short data);
    void WriteUInt16(unsigned short data);
    void WriteInt8(char data);
    void WriteUInt8(unsigned char data);
    // ⚠ 写侧编码约定（须与读侧配对）
    //   WriteVarInt*  -> zigzag（协议 zigzag32/zigzag64，如 GameMode、BlockCoordinates.x/z）
    //   WriteVarUInt* -> 纯 LEB128（varint / varint64 / lu64，以及全部计数与长度前缀）
    // 两侧名字对称但语义不对称，曾导致「自己写的包自己读不回」。
    void WriteVarInt(int data);
    void WriteVarUInt(unsigned int data);
    // 用标准 <cstdint> 的定长类型，不用 MSVC 关键字 __int64。
    // __int64 在非 MSVC 下靠 platform/PlatformCompat.h 的 `#define __int64 long long`
    // 兜住 —— 那是个会顺着本头文件泄漏进上百个 TU 的全局宏（本头被 Packets/ 与
    // Python/ 几乎全体包含），且依赖包含顺序。改成 int64_t/uint64_t 后本文件不再
    // 需要该宏，跨平台语义由标准头保证。
    void WriteVarInt64(int64_t data);
    void WriteVarUInt64(uint64_t data);

    void WriteUInt32_Big(unsigned int data);
    void WriteVec3(const Vec3& data);
    void WriteVec2(const Vec2& data);
    void WriteVec3d(const Vec3d& data);
    // 协议 BlockCoordinates / UBlockPos：x = zigzag32, y = varuint32, z = zigzag32。
    // 与 WriteVec3d（3 个定长 int32，共 12 字节）**不是**同一种编码 ——
    // 协议里的方块坐标一律是变长形式，定长写法会被服务端整包读错位。
    void WriteUBlockPos(const Vec3d& data);
    static size_t int_to_varint(int64_t value, uint8_t* out);
    static size_t uint_to_varint(uint64_t value, uint8_t* out);
    // 旧签名：不感知缓冲区长度（等价于 avail = SIZE_MAX）。
    // 仅用于「已确认缓冲区足够长」的内部场景；处理外部输入请用带 avail 的版本。
    static size_t varint_to_int(const uint8_t* data, int64_t* value);
    static size_t varint_to_uint(const uint8_t* data, uint64_t* value);

    // 带可读长度上限的版本：avail 为 data 起可安全读取的字节数。
    // 数据被截断（在读完 varint 前已到 avail）或编码非法时返回 0。
    static size_t varint_to_int(const uint8_t* data, size_t avail, int64_t* value);
    static size_t varint_to_uint(const uint8_t* data, size_t avail, uint64_t* value);
    static size_t calculateVarintSizeFast(int32_t value);

    // 获取buffer中的数据指针
    const uint8_t* data() const;

    std::vector<unsigned char> vect();
    // 与 vect() 同义，但**把内部缓冲区交出**（拿走后本 writer 的 size 归零、
    // 容量保留）。用于 Serializ() 这种「构完就把字节丢给下游」的场景：
    // vect() 是拷贝构造（整包再贴一次）。
    std::vector<unsigned char> take();
    // 获取当前数据大小
    size_t size() const;

    // 获取当前buffer容量
    size_t capacity() const;

    // 清空buffer(不释放内存)
    void clear();

    // 预留空间
    void reserve(size_t newCapacity);

    // 收缩buffer到实际大小
    void WriteFloat(float data);
    // 物品相关写入函数
    void WriteItemInstance(const ItemInstance& item);
    void WriteNBTData(const std::unordered_map<std::string, std::string>& nbt);
    void WriteStringVector(const std::vector<std::string>& strings);


    // 写入Varint32（有符号变长整数写入）
    void WriteVarInt32(int32_t value);
    void WriteVarUInt32(uint32_t value);
    void WriteBool(bool value);
    void WriteByteSlice(const uint8_t* data, size_t size);
    void WriteStringUTF(const std::string& str);
private:
    uint8_t* m_buffer;    // 数据缓冲区
    size_t m_size;        // 当前数据大小
    size_t m_capacity;    // 当前缓冲区容量

    // 内部扩容函数
    void grow(size_t minCapacity);
};

#endif // DYNAMIC_BUFFER_H
