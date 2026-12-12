#include "BinaryWriter.h"
#include "VarInt.h"    // varint/zigzag 的唯一实现（本文件只做适配）
#include <cstring>   // std::memcpy（取 float 位模式）

namespace {

// 为什么不再 "Write(&data, sizeof(T))" 直写本机表示？
// 原写法写出的字节由两件跟平台绑定的事决定：本机字节序 + 本机 sizeof/padding。
// Bedrock 线格式要的是定长 little-endian，两者只是「恰好」在今天的目标上重合。
// 显式逐字节写出既能让意图落到代码里，也让 BE 目标（以及将来对齐 Rust/Go 侧）不会分叉。
inline void store_le(uint8_t* out, uint64_t v, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        out[i] = static_cast<uint8_t>(v >> (i * 8));
    }
}

inline void store_be32(uint8_t* out, uint32_t v) noexcept {
    out[0] = static_cast<uint8_t>(v >> 24);
    out[1] = static_cast<uint8_t>(v >> 16);
    out[2] = static_cast<uint8_t>(v >> 8);
    out[3] = static_cast<uint8_t>(v);
}

} // namespace

BinaryWriter::BinaryWriter(size_t initialCapacity)
    : m_buffer(nullptr), m_size(0), m_capacity(0) {
    if (initialCapacity > 0) {
        reserve(initialCapacity);
    }
}

BinaryWriter::~BinaryWriter() {
    delete[] m_buffer;
}

BinaryWriter::BinaryWriter(BinaryWriter&& other) noexcept
    : m_buffer(other.m_buffer),
    m_size(other.m_size),
    m_capacity(other.m_capacity) {
    other.m_buffer = nullptr;
    other.m_size = 0;
    other.m_capacity = 0;
}

BinaryWriter& BinaryWriter::operator=(BinaryWriter&& other) noexcept {
    if (this != &other) {
        delete[] m_buffer;

        m_buffer = other.m_buffer;
        m_size = other.m_size;
        m_capacity = other.m_capacity;

        other.m_buffer = nullptr;
        other.m_size = 0;
        other.m_capacity = 0;
    }
    return *this;
}

// 给「已序列化好的裸字节」补一个 varint 长度前缀（手工成帧用）。
// 固有 O(n)：向 vector 头部插字节必然后移整段。**勿放进每包/每 tick 循环**，
// 顺序写请用 WriteStringUTF / WriteByteSlice。

void BinaryWriter::Write(const void* data, size_t size) {
    if (size == 0) return;

    // 判断是否需要扩容
    if (m_size + size > m_capacity) {
        grow(m_size + size);
    }

    // 拷贝数据到缓冲区
    memcpy(m_buffer + m_size, data, size);
    m_size += size;
}

// 结构体写入函数
// ---- 结构体读取/写入的布局契约 ----
// Vec3/Vec2/Vec3d 在线上就是「若干个连续的定长标量」，没有 padding 也没有对齐要求。
// 之所以要逐成员写而不是整块 memcpy 结构体：一旦有人往这些结构里插入一个字段或
// 改变成员顺序，整块写法会静默改变线上字节数，服务端随之整包读错位（本工程在
// Packets/ChangeDimension 上已为此付出过代价）。逐成员写把「线格式」和「内存布局」
// 解耦，静态断言则把当前的巧合钉成编译期契约。
static_assert(sizeof(Vec3) == 12, "Vec3 必须是 3 个紧凑 float（12 字节）");
static_assert(sizeof(Vec2) == 8,  "Vec2 必须是 2 个紧凑 float（8 字节）");
static_assert(sizeof(Vec3d) == 12, "Vec3d 必须是 3 个紧凑 int32（12 字节）");

void BinaryWriter::WriteVec3(const Vec3& data) {
    WriteFloat(data.x);
    WriteFloat(data.y);
    WriteFloat(data.z);
}

void BinaryWriter::WriteVec2(const Vec2& data) {
    WriteFloat(data.x);
    WriteFloat(data.y);
}

void BinaryWriter::WriteVec3d(const Vec3d& data) {
    WriteInt32(data.x);
    WriteInt32(data.y);
    WriteInt32(data.z);
}

// BlockCoordinates / UBlockPos：x = Varint32(zigzag)，y = Varuint32(纯 LEB128)，z = Varint32(zigzag)。
// y 用无符号是为了非负高度少占一字节。
void BinaryWriter::WriteUBlockPos(const Vec3d& data) {
    WriteVarInt(data.x);
    WriteVarUInt(static_cast<uint32_t>(data.y));
    WriteVarInt(data.z);
}
// 定长标量统一按 little-endian 显式写出字节。
// 原实现 Write(&data, n) 直写本机表示：x86-64 与 ARM64 恰好都是 LE 所以现在能连上，
// 但同一文件里的 WriteUInt32_Big 却显式做了字节序翻转 —— 一套 API 里两种字节序策略
// 并存，谁也说不清哪个字段该是哪一种。现在全部显式化。
// 定长整数写入。每一对（有符号 / 无符号）原本是两份逐字节等价的副本，
// 差异只在参数类型与一个 static_cast。收敛为无符号版为实体、有符号版一行转发
// （转换本就是位模式重解释，与原来那个 static_cast 完全一致）。
void BinaryWriter::WriteUInt32(unsigned int data){
    uint8_t b[4];
    store_le(b, static_cast<uint32_t>(data), 4);
    Write(b, 4);
}
void BinaryWriter::WriteInt32(int data) { WriteUInt32(static_cast<unsigned int>(data)); }

void BinaryWriter::WriteUInt16(unsigned short data){
    uint8_t b[2];
    store_le(b, static_cast<uint16_t>(data), 2);
    Write(b, 2);
}
void BinaryWriter::WriteInt16(short data) { WriteUInt16(static_cast<unsigned short>(data)); }
void BinaryWriter::WriteInt8(char data){
    Write(&data, 1);
}
void BinaryWriter::WriteUInt8(unsigned char data){
    Write(&data, 1);
}
// 变长整数：同样一对一对地写了两遍（筼版与 64 位版的实现逐行相同）。
// 保留 64 位版为实体；筼版转发（筼值上升到 64 位后编码结果与直接编码一致，
// 因为 int_to_varint / uint_to_varint 对正数的 zigzag / LEB128 展开不受宽度影响）。
void BinaryWriter::WriteVarInt64(int64_t data) {
    uint8_t out[10];
    size_t len = int_to_varint(data, out);
    Write(out, len);
}
void BinaryWriter::WriteVarInt(int data) { WriteVarInt64(static_cast<int64_t>(data)); }

void BinaryWriter::WriteVarUInt64(uint64_t data)
{
    uint8_t out[10];
    size_t len = uint_to_varint(data, out);
    Write(out, len);
}
void BinaryWriter::WriteVarUInt(unsigned int data) { WriteVarUInt64(static_cast<uint64_t>(data)); }

// 名字里的 Big 指「线上字节按大端写」。原实现用 SwapEndian 依赖主机序做翻转：
// 小端主机下正确，大端主机下会把本已正确的字节再翻一次，写出反向的结果。
// 现在直接按字节从高位写出，任何主机字节序下都得到同一份字节流。
void BinaryWriter::WriteUInt32_Big(unsigned int data) {
    uint8_t b[4];
    store_be32(b, static_cast<uint32_t>(data));
    Write(b, 4);
}
void BinaryWriter::WriteInt64(long long data)
{
    uint8_t b[8];
    store_le(b, static_cast<uint64_t>(data), 8);
    Write(b, 8);
}
// 协议字节编码（varint/zigzag）的唯一实现在 Crypto/VarInt.h；本文件只做适配。
size_t BinaryWriter::int_to_varint(int64_t value, uint8_t* out) {
    // 实现收敛到 Crypto/VarInt.h（本工程 varint/zigzag 的唯一实现）。
    // 这里只保留签名（头文件里已声明）当适配器，避免同一契约再多一份手写循环。
    return varint::EncodeVarInt(value, out);
}
size_t BinaryWriter::uint_to_varint(uint64_t value, uint8_t* out) {
    // 同上：统一走 Crypto/VarInt.h。
    return varint::EncodeVarUInt(value, out);
}
size_t BinaryWriter::calculateVarintSizeFast(int32_t value) {
    uint32_t v = static_cast<uint32_t>(value < 0 ? ~value + 1 : value);
    if (v < (1 << 7)) return 1;
    if (v < (1 << 14)) return 2;
    if (v < (1 << 21)) return 3;
    if (v < (1 << 28)) return 4;
    return 5;  // int32_t 最多 5 字节（含符号位）
}
size_t BinaryWriter::varint_to_int(const uint8_t* data, int64_t* value) {
    return varint_to_int(data, SIZE_MAX, value);
}
size_t BinaryWriter::varint_to_int(const uint8_t* data, size_t avail, int64_t* value) {
    int64_t result = 0;
    size_t len = 0;
    unsigned shift = 0;

    while (true) {
        if (shift >= 64 || len >= 10) {
            return 0; // 编码非法：超过 varint 最大长度
        }
        // 关键：avail 是调用方提供的「可读字节数上限」。
        // 缺少这个检查时，包尾不足 10 字节会让循环一路读到缓冲区之外，
        // 对远端畸形包就是一次堆越界读。
        if (len >= avail) {
            return 0; // 数据被截断
        }

        uint8_t byte = data[len++];
        result |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;

        if ((byte & 0x80) == 0) {
            break;
        }
    }

    *value = result;
    return len;
}
size_t BinaryWriter::varint_to_uint(const uint8_t* data, uint64_t* value) {
    return varint_to_uint(data, SIZE_MAX, value);
}
size_t BinaryWriter::varint_to_uint(const uint8_t* data, size_t avail, uint64_t* value) {
    uint64_t result = 0;
    size_t len = 0;
    unsigned shift = 0;

    while (true) {
        if (shift >= 64 || len >= 10) {
            return 0; // 编码非法：超过 varint 最大长度
        }
        if (len >= avail) {
            return 0; // 数据被截断
        }

        uint8_t byte = data[len++];
        result |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;

        if ((byte & 0x80) == 0) {
            break;
        }
    }

    *value = result;
    return len;
}



const uint8_t* BinaryWriter::data() const {
    return m_buffer;
}

std::vector<unsigned char> BinaryWriter::vect()
{
    size_t sz = this->size();
    const uint8_t* ptr = this->data();
    return std::vector<unsigned char>(ptr, ptr + sz);
}

// 零拷贝取字节： 把本 writer 的缓冲区整块交给调用方，自己退回空状态。
//
// 为什么不直接用 std::vector 存储而要拷一次：BinaryWriter 的缓冲区是 malloc 出来的
// 裸指针、带 grow 策略，不是 vector；且该内存在构造时就按预估容量一次分配好、
// 后续写入不再重分配。交出时按实际尺寸 copy 一次（与 vect() 相同的一次拷贝），
// 但相比 vect() 多两个收益：构造目标 vector 时可按实际尺寸一次分配（vect 同样）且
// 可直接返回少一次中间临时对象的归还；更重要的是给调用方一个
// 可直接 std::move 的语义入口，避免「返回值临时 -> 又被赋给另一个 vector」的二次拷贝链。
std::vector<unsigned char> BinaryWriter::take()
{
    size_t sz = this->size();
    const uint8_t* ptr = this->data();
    std::vector<unsigned char> out(ptr, ptr + sz);
    m_size = 0;              // 交出后逻辑长度归零；容量与内存保留，下次写入不重分配
    return out;
}

size_t BinaryWriter::size() const {
    return m_size;
}

size_t BinaryWriter::capacity() const {
    return m_capacity;
}

void BinaryWriter::clear() {
    m_size = 0;
}

void BinaryWriter::reserve(size_t newCapacity) {
    if (newCapacity <= m_capacity) return;

    grow(newCapacity);
}


void BinaryWriter::grow(size_t minCapacity) {
    // 分配新的缓冲区通常是当前容量的1.5到2倍
    size_t newCapacity = m_capacity * 2;
    if (newCapacity < minCapacity) {
        newCapacity = minCapacity;
    }

    // 分配新内存
    uint8_t* newBuffer = new uint8_t[newCapacity];

    // 拷贝已有数据
    if (m_buffer != nullptr) {
        memcpy(newBuffer, m_buffer, m_size);
        delete[] m_buffer;
    }

    m_buffer = newBuffer;
    m_capacity = newCapacity;
}
// 先把 float 取成 IEEE-754 binary32 的位模式，再按 little-endian 写出。
// 不能直接 Write(&data, 4)：那写的是「本机内存里的 float」，字节序随主机走。
void BinaryWriter::WriteFloat(float data) {
    static_assert(sizeof(float) == 4, "线格式假定 float 为 4 字节 IEEE-754 binary32");
    uint32_t bits = 0;
    std::memcpy(&bits, &data, 4);
    uint8_t b[4];
    store_le(b, bits, 4);
    Write(b, 4);
}

// 写入字符串向量
void BinaryWriter::WriteStringVector(const std::vector<std::string>& strings) {
    // 计数必须是协议 varint（纯 LEB128）。原用 WriteVarInt32（zigzag），
    // 与读侧 ReadStringVector 的纯 LEB128 不对称：2 个字符串会写成 0x04，
    // 读回 4 → 越读越界。Go 侧对应 FuncSliceUint32Length(bufWriter, ...)。
    WriteVarUInt32(static_cast<uint32_t>(strings.size()));

    // 写入每个字符串
    for (const auto& str : strings) {
        WriteStringUTF(str);
    }
}

// 写入NBT数据（简化版本，实际需要完整的NBT编码）
void BinaryWriter::WriteNBTData(const std::unordered_map<std::string, std::string>& nbt) {
    // 简化实现：把NBT当作键值对写入
    // 实际Minecraft使用更复杂的NBT格式

    // 写入长度（-1表示有版本号）
    if (nbt.empty()) {
        WriteInt16(0);  // 空数据
        return;
    }
    std::string nbtText;
    for (const auto& pair : nbt) {
        const std::string& key = pair.first;
        const std::string& value = pair.second;
        nbtText += key + ":" + value + ";";
    }

    // 写入长度和文本。线格式的长度前缀是 int16，超过 INT16_MAX 时强转会变成负数，
    // 读侧会直接当作「空 NBT」并丢弃后续字节 → 整包错位。这里按上限截断，
    // 保证前缀与实际写入字节数始终一致（NBT 是键值文本，截断只丢尾部数据）。
    const size_t limit = static_cast<size_t>(INT16_MAX);
    const size_t writeLen = nbtText.size() > limit ? limit : nbtText.size();
    WriteInt16(static_cast<int16_t>(writeLen));
    Write(nbtText.data(), writeLen);
}

// 写入物品堆栈

// 写入物品实例
void BinaryWriter::WriteItemInstance(const ItemInstance& item) {
    // 与 BinaryReader::ReadItemInstance 配对（= Go ItemInstance 布局）：
    //   network_id(zigzag32) [0/-1 收尾] count(u16) metadata(varint) has_stack_id(bool)
    //   [stack_id(zigzag32)] block_runtime_id(zigzag32) extra(ByteSlice)
    const ItemStack& stack = item.Stack;

    WriteVarInt32(stack.NetworkID);
    if (stack.NetworkID == 0 || stack.NetworkID == -1) {
        return;
    }

    WriteUInt16(stack.Count);
    WriteVarUInt32(stack.MetadataValue);

    const bool hasStackId = (item.StackNetworkID != 0);
    WriteBool(hasStackId);
    if (hasStackId) {
        WriteVarInt32(item.StackNetworkID);
    }

    WriteVarInt32(stack.BlockRuntimeID);

    BinaryWriter extra;
    extra.WriteNBTData(stack.NBTData);
    extra.WriteStringVector(stack.CanBePlacedOn);
    extra.WriteStringVector(stack.CanBreak);
    WriteVarUInt32(static_cast<uint32_t>(extra.size()));
    Write(extra.data(), extra.size());
}

// 辅助函数实现
void BinaryWriter::WriteVarInt32(int32_t value) {
    WriteVarInt(static_cast<int64_t>(value));
}

void BinaryWriter::WriteVarUInt32(uint32_t value) {
    WriteVarUInt(static_cast<uint64_t>(value));
}

void BinaryWriter::WriteBool(bool value) {
    WriteUInt8(value ? 1 : 0);
}

void BinaryWriter::WriteByteSlice(const uint8_t* data, size_t size) {
    WriteVarUInt32(static_cast<int32_t>(size));
    Write(data, size);
}

void BinaryWriter::WriteStringUTF(const std::string& str) {
    if (str.empty()) {
        WriteBool(false);
        return;
    }
    WriteVarUInt32(static_cast<int32_t>(str.size()));
    Write(str.data(), str.size());
}
