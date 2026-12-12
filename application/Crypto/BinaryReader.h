#pragma once
#include "BinaryWriter.h"
#include <algorithm> // for std::move
#include <cstring>   // for memcpy
class BinaryReader
{
public:
    // 借用标记类型：用于区分"拥有缓冲区"与"借用外部缓冲区"的构造方式
    // 借用模式下不复制数据，析构时不释放缓冲区，避免热路径中的不必要 alloc+memcpy
    struct borrow_t {};
    static constexpr borrow_t borrow{};

    // 构造函数（拥有语义：复制外部数据，析构时释放）
    explicit BinaryReader(void* data, int length);

    // 借用构造函数（不复制，不释放；调用者需保证数据在 reader 生命周期内存活）
    // 用于 ConnectInstance::HandlePacket 等热路径，避免每包一次 new[] + memcpy
    BinaryReader(const uint8_t* data, size_t length, borrow_t) noexcept;

    // 析构函数
    ~BinaryReader();

    // 禁止拷贝构造和拷贝赋值
    BinaryReader(const BinaryReader&) = delete;
    BinaryReader& operator=(const BinaryReader&) = delete;

    // 移动构造函数
    BinaryReader(BinaryReader&& other) noexcept;

    // 移动赋值运算符
    BinaryReader& operator=(BinaryReader&& other) noexcept;

    // 写入数据到buffer
    void* Read(size_t size);
    int ReadInt32();
    unsigned int ReadUInt32();
    long long ReadInt64();
    short ReadInt16();
    unsigned short ReadUInt16();
    char ReadInt8();
    unsigned char ReadUInt8();
    int ReadVarInt_out(uint32_t&);
    int ReadVarInt();
    unsigned int ReadVarUInt();
    int64_t ReadVarInt64();
    uint64_t ReadVarUInt64();

    // ⚠ 读侧编码约定（须与写侧配对）
    //   ReadVarInt* / ReadVarUInt* -> 纯 LEB128（varint / varint64 / lu64，以及全部计数与长度前缀）
    //   ReadZigZag32/64            -> zigzag 解码（协议标 zigzag32/zigzag64 的字段）
    // 两者线上字节同构，只能由协议声明区分，无法自动判符号。
    uint32_t ReadZigZag32();
    uint64_t ReadZigZag64();

    unsigned int ReadUInt32_Big();
    Vec3 ReadVec3();
    Vec2 ReadVec2();
    // 协议 BlockCoordinates / UBlockPos：x = zigzag32, y = varuint32, z = zigzag32。
    // 注意：其 x/y/z 编码与「3 个定长 int32」不同，勿混用。
    Vec3d ReadUBlockPos();
    // 在原有函数后面添加
    float ReadFloat();

    // 物品相关读取函数
    void ReadItemStack(ItemStack& item);
    void ReadItemInstance(ItemInstance& item);
    void ReadNBTData(std::unordered_map<std::string, std::string>& nbt);
    void ReadStringVector(std::vector<std::string>& strings);

    // 辅助读取函数
    uint32_t ReadVarInt32(int32_t& value);
    uint32_t ReadVarUInt32(uint32_t& value);
    void ReadBool(bool& value);
    void ReadByteSlice(std::vector<uint8_t>& data);
    void ReadStringUTF(std::string& str);
    std::string ReadString();




    // 获取buffer中的数据指针
    const uint8_t* data() const;

    // 剩余可读字节数。用于把「从线上读到的计数」限制在物理可行范围内：
    // 一个数组元素至少占 1 字节，故元素数不可能超过剩余字节数。
    // 缺少这个约束时，畸形包里的 count=0xFFFFFFFF 会让 reserve() 直接尝试
    // 申请数十 GB（Termux 上瞬间 OOM），随后循环还要空转数十亿次。
    size_t remaining() const { return m_size > m_pointer ? m_size - m_pointer : 0; }

    size_t m_pointer;    // 当前缓冲区容量
private:
    void* m_reade(size_t size);
    uint8_t* m_buffer;    // 数据缓冲区
    size_t m_size;        // 当前数据大小
    bool m_owns;          // 是否拥有 m_buffer（拥有则在析构时 delete[]）

    // 内部扩容函数
    //void grow(size_t minCapacity);
};

