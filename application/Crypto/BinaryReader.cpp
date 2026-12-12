#include "BinaryReader.h"
BinaryReader::BinaryReader(void* data, int length)
    : m_buffer(nullptr), m_size(0), m_pointer(0), m_owns(true) {
    if (length == 0)
        return;
    m_size = length;
    m_buffer = new uint8_t[length];
    memcpy(m_buffer, data, length);
}

// 借用构造：不复制数据，不释放。调用者需保证 data 在 reader 生命周期内有效
BinaryReader::BinaryReader(const uint8_t* data, size_t length, borrow_t) noexcept
    : m_buffer(const_cast<uint8_t*>(data)),
      m_size(length),
      m_pointer(0),
      m_owns(false) {
}

BinaryReader::~BinaryReader() {
    if (m_owns) delete[] m_buffer;
}
BinaryReader::BinaryReader(BinaryReader&& other) noexcept
    : m_buffer(other.m_buffer),
      m_size(other.m_size),
      m_pointer(other.m_pointer),
      m_owns(other.m_owns) {
    other.m_buffer = nullptr;
    other.m_size = 0;
    other.m_pointer = 0;
    other.m_owns = false;
}
BinaryReader& BinaryReader::operator=(BinaryReader&& other) noexcept {
    if (this != &other) {
        if (m_owns) delete[] m_buffer;

        m_buffer = other.m_buffer;
        m_size = other.m_size;
        m_pointer = other.m_pointer;
        m_owns = other.m_owns;

        other.m_buffer = nullptr;
        other.m_size = 0;
        other.m_pointer = 0;
        other.m_owns = false;
    }
    return *this;
}
void* BinaryReader::Read(size_t size) {
    // 与 m_reade 完全等价，原先是两份逐字相同的实现：任何边界修正都必须改两处，
    // 漏改一处就会出现「一处防越界、一处不防」的隐蔽不一致，故统一收敛到 m_reade。
    // 边界检查：若读取范围越过缓冲区末端，返回 nullptr 且不推进指针
    // 这避免了越界 memcpy 和后续字段读垃圾值引起的 length_error 异常
    return m_reade(size);
}
void* BinaryReader::m_reade(size_t size) {
    if (size == 0) return 0;
    // 减法写法而不是 `m_pointer + size > m_size`：后者在 size 极大时会让加法回绕。
    // 例如 size = SIZE_MAX、m_pointer = 8 时 8 + SIZE_MAX 回绕成 7，7 > m_size 不成立，
    // 检查被绕过，随后 `m_buffer + m_pointer` 返回一个远在缓冲区之外的指针 —— 调用方
    // 只要 memcpy 就会越界读。当前 14 处调用点的 size 都已被前置边界夹住，故不可达，
    // 但这是把「安全」押在调用方纪律上；减法写法与调用点无关，恒成立。
    if (m_pointer > m_size) return nullptr;             // 指针本身已越界（不应发生）
    if (size > m_size - m_pointer) return nullptr;

    void* p = (void*)(m_buffer + m_pointer);
    m_pointer += size;
    return p;
}
//  定长标量的解包助手（放在匿名 namespace，仅本 TU 可见）
namespace {

// 为什么要绕开 "(T*)ptr" 强转解引用？原写法同时踩了三个坑：
//   1. 严格别名违规（[basic.lval]/11）：把 uint8_t* 强转成 int*/short*/float* 再解引用，

// 按 little-endian 组装 n 个字节（n <= 8）。调用方保证 ptr 有效且长度足够。
inline uint64_t load_le(const uint8_t* p, size_t n) noexcept {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

// 按 big-endian 组装 4 个字节（供 ReadUInt32_Big 使用，语义等价于「按大端解释」）。
inline uint64_t load_be32(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(p[0]) << 24)
         | (static_cast<uint64_t>(p[1]) << 16)
         | (static_cast<uint64_t>(p[2]) << 8)
         |  static_cast<uint64_t>(p[3]);
}

} // namespace

// 结构体读取
// Vec3/Vec2 由 3/2 个 float 顺序构成，线上就是「连续的 LE float」。原写法把缓冲区
// 指针强转成 Vec3* 解引用，同样踩别名 + 对齐两个坑（见 load_le 的注释）。
// 这里改用 memcpy 落到局部对象：memcpy 是标准认可的字节复制通道，不受严格别名约束，
// 也不要求目标地址对齐，在 ARM 上由编译器展开成安全的逐字节/半字搬运。
// 逐成员按 LE 取位模式再 memcpy 到 float（与写侧 WriteVec3/WriteVec2 的 WriteFloat 对称）。
// 整块 memcpy(sizeof(Vec3)) 只解决别名与对齐，没解决字节序：大端目标上三个分量全反。
static inline float load_le_f32(const uint8_t* p) noexcept {
    const uint32_t bits = static_cast<uint32_t>(load_le(p, 4));
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

Vec3 BinaryReader::ReadVec3() {
    static_assert(sizeof(Vec3) == 12,
        "Vec3 必须是 3 个紧凑 float（12 字节）：出现 padding 会让线上字节数漂移");
    Vec3 v{};
    if (const uint8_t* p = static_cast<const uint8_t*>(m_reade(sizeof(Vec3)))) {
        v.x = load_le_f32(p);
        v.y = load_le_f32(p + 4);
        v.z = load_le_f32(p + 8);
    }
    return v;
}

Vec2 BinaryReader::ReadVec2() {
    static_assert(sizeof(Vec2) == 8,
        "Vec2 必须是 2 个紧凑 float（8 字节）：出现 padding 会让线上字节数漂移");
    Vec2 v{};
    if (const uint8_t* p = static_cast<const uint8_t*>(m_reade(sizeof(Vec2)))) {
        v.x = load_le_f32(p);
        v.y = load_le_f32(p + 4);
    }
    return v;
}

// 协议 BlockCoordinates / UBlockPos（gophertunnel Reader.UBlockPos）：
//   x = zigzag32  y = varuint32  z = zigzag32
// 注意：其 x/y/z 编码与「3 个定长 int32」不同。方块坐标一律走这里。
Vec3d BinaryReader::ReadUBlockPos() {
    Vec3d p{};
    p.x = static_cast<int>(ReadZigZag32());
    p.y = static_cast<int>(ReadVarUInt());
    p.z = static_cast<int>(ReadZigZag32());
    return p;
}
// 以下标量读取统一「越界返回 0」：m_reade() 越界返回 nullptr，**必须在解引用前判空**。
// 输入是服务端下发的不可信数据，截断包即可触发访问违规（DoS 面）。
int BinaryReader::ReadInt32() {
    const uint8_t* p = static_cast<const uint8_t*>(m_reade(4));
    return p ? static_cast<int>(static_cast<uint32_t>(load_le(p, 4))) : 0;
}
unsigned int BinaryReader::ReadUInt32() {
    const uint8_t* p = static_cast<const uint8_t*>(m_reade(4));
    return p ? static_cast<unsigned int>(load_le(p, 4)) : 0u;
}
short BinaryReader::ReadInt16() {
    const uint8_t* p = static_cast<const uint8_t*>(m_reade(2));
    return p ? static_cast<short>(static_cast<uint16_t>(load_le(p, 2))) : 0;
}
unsigned short BinaryReader::ReadUInt16() {
    const uint8_t* p = static_cast<const uint8_t*>(m_reade(2));
    return p ? static_cast<unsigned short>(load_le(p, 2)) : 0u;
}
char BinaryReader::ReadInt8() {
    char* data = (char*)m_reade(1);
    return data ? *data : 0;
}
unsigned char BinaryReader::ReadUInt8() {
    unsigned char* data = (unsigned char*)m_reade(1);
    return data ? *data : 0u;
}

// 名字里的 Big 指「线上字节按大端解释」。原实现先按主机序解引用再做 SwapEndian，
// 在小端主机上结果与这里一致；在大端主机上会反着抵消，读出错误的值。
// 现在直接按字节从高位组装，任何主机字节序下都得到同一个结果。
unsigned int BinaryReader::ReadUInt32_Big() {
    const uint8_t* p = static_cast<const uint8_t*>(m_reade(4));
    return p ? static_cast<unsigned int>(load_be32(p)) : 0u;
}

const uint8_t* BinaryReader::data() const {
    return m_buffer;
}

// ReadVarInt 系列：先算剩余长度并把 avail 传给底层，避免包尾不足时堆越界读；
// 不足时返回 0 且不推进指针，由调用方按「包结束」处理。
int BinaryReader::ReadVarInt() {
    int64_t length = 0;
    size_t avail = (m_pointer < m_size) ? (m_size - m_pointer) : 0;
    size_t len = BinaryWriter::varint_to_int(m_buffer + m_pointer, avail, &length);
    m_pointer += len;
    return (int)length;
}
int BinaryReader::ReadVarInt_out(uint32_t& readpot) {
    int64_t length = 0;
    size_t avail = (m_pointer < m_size) ? (m_size - m_pointer) : 0;
    size_t len = BinaryWriter::varint_to_int(m_buffer + m_pointer, avail, &length);
    m_pointer += len;
    readpot = (uint32_t)len;
    return (int)length;
}
unsigned int BinaryReader::ReadVarUInt() {
    uint64_t length = 0;
    size_t avail = (m_pointer < m_size) ? (m_size - m_pointer) : 0;
    size_t len = BinaryWriter::varint_to_uint(m_buffer + m_pointer, avail, &length);
    m_pointer += len;
    return (unsigned int)length;
}

int64_t BinaryReader::ReadVarInt64()
{
    int64_t length = 0;
    size_t avail = (m_pointer < m_size) ? (m_size - m_pointer) : 0;
    size_t len = BinaryWriter::varint_to_int(m_buffer + m_pointer, avail, &length);
    m_pointer += len;
    return length;
}

uint64_t BinaryReader::ReadVarUInt64()
{
    uint64_t value = 0;
    size_t avail = (m_pointer < m_size) ? (m_size - m_pointer) : 0;
    size_t len = BinaryWriter::varint_to_uint(m_buffer + m_pointer, avail, &value);
    m_pointer += len;
    return value;
}

// zigzag 解码（协议 zigzag32 / zigzag64）。
// 与 WriteVarInt/WriteVarInt64（写侧 zigzag）严格配对：否则 5 会被读成 10、-1 会被读成 1。
// 越界/截断时 varint_to_uint 返回 0（不推进指针），这里退化为 0，调用方按「包结束」处理。
uint32_t BinaryReader::ReadZigZag32()
{
    uint64_t raw = 0;
    size_t avail = (m_pointer < m_size) ? (m_size - m_pointer) : 0;
    size_t len = BinaryWriter::varint_to_uint(m_buffer + m_pointer, avail, &raw);
    m_pointer += len;
    return static_cast<uint32_t>((raw >> 1) ^ static_cast<uint64_t>(-static_cast<int64_t>(raw & 1u)));
}

uint64_t BinaryReader::ReadZigZag64()
{
    uint64_t raw = 0;
    size_t avail = (m_pointer < m_size) ? (m_size - m_pointer) : 0;
    size_t len = BinaryWriter::varint_to_uint(m_buffer + m_pointer, avail, &raw);
    m_pointer += len;
    return (raw >> 1) ^ static_cast<uint64_t>(-static_cast<int64_t>(raw & 1u));
}

long long BinaryReader::ReadInt64()
{
    const uint8_t* p = static_cast<const uint8_t*>(m_reade(8));
    return p ? static_cast<long long>(load_le(p, 8)) : 0;
}
// float 走 memcpy 而不是数值强转：线上这 4 个字节是 IEEE-754 binary32 的位模式，
// 必须让编译器按 float 重新解释，不能先组装成整数再强转（那会做数值转换
// 而非位重解释，把 0x3F800000 变成 1065353216.0f 而不是 1.0f）。
// 但「位重解释」必须在**取完 little-endian 位模式之后**做：直接 memcpy(p, 4) 拿到的是
// 主机字节序的位模式，大端目标上会得到字节反转的 float（如 1.0f → 4.6e-41f），
// 而写侧 BinaryWriter::WriteFloat 早已是 store_le 显式 LE，两侧策略由此不对称。
// 先 load_le 组装出正确的位模式，再 memcpy 到 float。
float BinaryReader::ReadFloat() {
    static_assert(sizeof(float) == 4, "线格式假定 float 为 4 字节 IEEE-754 binary32");
    float v = 0.0f;
    if (const uint8_t* p = static_cast<const uint8_t*>(m_reade(4))) {
        const uint32_t bits = static_cast<uint32_t>(load_le(p, 4));
        std::memcpy(&v, &bits, sizeof(v));
    }
    return v;
}

// 读取字符串向量
void BinaryReader::ReadStringVector(std::vector<std::string>& strings) {
    // 计数是协议 varint（纯 LEB128），不是 zigzag32 —— 用 VarUInt 语义读
    uint32_t count = 0;
    ReadVarUInt32(count);

    strings.clear();
    // count is taken straight off the wire: clamp both the pre-allocation and
    // the loop to what the remaining bytes can physically hold (each element
    // needs at least its 1-byte length prefix). Without this, count=0xFFFFFFFF
    // means a multi-GB reserve() and billions of no-op iterations.
    const size_t bound = (static_cast<size_t>(count) < remaining())
                       ? static_cast<size_t>(count) : remaining();
    strings.reserve(bound);

    for (size_t i = 0; i < bound; i++) {
        std::string str;
        ReadStringUTF(str);
        strings.push_back(std::move(str));
    }
}

// 读取NBT数据（简化版本）
void BinaryReader::ReadNBTData(std::unordered_map<std::string, std::string>& nbt) {
    nbt.clear();

    int16_t length = ReadInt16();
    if (length <= 0) {
        return;
    }

    // 简单实现：读取文本格式
    std::vector<uint8_t> nbtBytes(length);
    // Read() 越过缓冲区末端时返回 nullptr，必须先判空再 memcpy。
    // 原实现直接把返回值交给 memcpy 的 src，畸形包（length 声称的长度
    // 超过实际剩余字节）会立刻触发 0xC0000005 访问冲突。
    void* src = Read(length);
    if (!src) {
        return;
    }
    memcpy(nbtBytes.data(), src, length);

    std::string nbtText(reinterpret_cast<char*>(nbtBytes.data()), length);

    // 解析键值对（简单实现）
    size_t pos = 0;
    while (pos < nbtText.size()) {
        size_t colonPos = nbtText.find(':', pos);
        if (colonPos == std::string::npos) break;

        size_t semicolonPos = nbtText.find(';', colonPos);
        if (semicolonPos == std::string::npos) break;

        std::string key = nbtText.substr(pos, colonPos - pos);
        std::string value = nbtText.substr(colonPos + 1, semicolonPos - colonPos - 1);

        nbt[key] = value;
        pos = semicolonPos + 1;
    }
}

// 读取物品堆栈
void BinaryReader::ReadItemStack(ItemStack& item) {

    // 读取网络ID —— 协议 Item.network_id 是 zigzag32，必须以 zigzag 解码。
    // 原实现用纯 LEB128 读，network_id=20 会读成 40、=5 会读成 10，整包物品全错位。
    item.NetworkID = static_cast<int32_t>(ReadZigZag32());

    // PhoenixBuilder specific changes 特殊处理
    if (item.NetworkID == 0 || item.NetworkID == -1) {
        item.Count = 0;
        item.MetadataValue = 0;
        item.BlockRuntimeID = 0;
        item.NBTData.clear();
        item.CanBePlacedOn.clear();
        item.CanBreak.clear();
        return;
    }

    // 读取基础信息
    item.Count = ReadUInt16();
    item.MetadataValue = ReadVarUInt();

    // 读取是否有网络ID
    bool hasNetID = false;
    ReadBool(hasNetID);

    // 如果有网络ID，读取之（这里暂时跳过，因为ItemStack没有这个字段）
    if (hasNetID) {
        // stack_id 也是 zigzag32
        int32_t stackNetworkID = static_cast<int32_t>(ReadZigZag32());
        (void)stackNetworkID;
        // 这个字段属于ItemInstance，不是ItemStack
        // 所以这里只是跳过数据
    }

    // 读取方块运行时ID（block_runtime_id 同样是 zigzag32）
    item.BlockRuntimeID = static_cast<int32_t>(ReadZigZag32());

    // 读取额外数据（ByteSlice 的长度前缀是协议 varint，纯 LEB128）
    int32_t extraDataSize = static_cast<int32_t>(ReadVarUInt());
    if (extraDataSize > 0) {
        // 创建一个临时的BinaryReader来解析额外数据
        const uint8_t* extraData = reinterpret_cast<const uint8_t*>(Read(extraDataSize));
        // 判空：Read 越界返回 nullptr，直接用它构造 reader 会在后续
        // 读取时解引用空指针；空指针 + 非零长度更是明确的未定义行为。
        if (!extraData) {
            // 数据被截断：保守地清空可选字段后返回，不抛异常（调用方按包处理）
            item.NBTData.clear();
            return;
        }
        // 借用构造：extraData 指向本 reader 自己的缓冲内部，而本 reader 在 extraReader
        // 全程存活，无需拷贝（两参数构造是拥有语义，会 new[] + memcpy 整段）。
        BinaryReader extraReader(extraData, static_cast<size_t>(extraDataSize),
                                 BinaryReader::borrow);

        // 读取NBT
        int16_t length = extraReader.ReadInt16();
        if (length == -1) {
            // 有版本号
            uint8_t version = extraReader.ReadUInt8();
            if (version == 1) {
                extraReader.ReadNBTData(item.NBTData);
            }
        }
        else if (length > 0) {
            extraReader.ReadNBTData(item.NBTData);
        }

        // 读取交互属性
        extraReader.ReadStringVector(item.CanBePlacedOn);
        extraReader.ReadStringVector(item.CanBreak);

        // 如果是盾牌，读取格挡时间戳
        if (item.NetworkID == 513) {  // 假设513是盾牌的ID
            int64_t blockingTick = extraReader.ReadInt64();
            // 这里可以存储到NBTData中
            item.NBTData["BlockingTick"] = std::to_string(blockingTick);
        }
    }
}

// 读取物品实例
void BinaryReader::ReadItemInstance(ItemInstance& item) {
    // 读取堆栈信息
    ReadItemStack(item.Stack);

    // 如果物品是空气，直接返回
    if (item.Stack.IsAir()) {
        item.HasNetworkID = false;
        item.StackNetworkID = 0;
        return;
    }

    // 读取是否有网络ID
    item.HasNetworkID = ReadUInt8() != 0;

    if (item.HasNetworkID) {
        // stack_id 是 zigzag32
        item.StackNetworkID = static_cast<int32_t>(ReadZigZag32());
    }
}

// 辅助函数实现
uint32_t BinaryReader::ReadVarInt32(int32_t& value) {
    uint32_t temp;
    value = static_cast<int32_t>(ReadVarInt_out(temp));
    return temp;
}

uint32_t BinaryReader::ReadVarUInt32(uint32_t& value) {
    uint32_t temp;
    value = static_cast<uint32_t>(ReadVarInt_out(temp));
    return temp;
}

void BinaryReader::ReadBool(bool& value) {
    value = ReadUInt8() != 0;
}

void BinaryReader::ReadByteSlice(std::vector<uint8_t>& data) {
    // 长度前缀 = 协议 varint（纯 LEB128）
    uint32_t size = 0;
    ReadVarUInt32(size);

    // 合法性检查：size 非正、或超 max_size()，均清空不抛异常
    // 避免 length_error / 越界 memcpy 导致 CallBackException
    if (size <= 0 || (size_t)size > data.max_size()) {
        data.clear();
        return;
    }

    // 以 Read() 的返回值判可读性并取指针；越界时它返回 nullptr，不要自己算
    // size > m_size - m_pointer 再 memcpy（条件写漏就是 memcpy(nullptr, ...) 的 UB）。
    const void* src = Read((size_t)size);
    if (!src) {
        data.clear();
        return;
    }

    data.resize(size);
    memcpy(data.data(), src, size);
}

void BinaryReader::ReadStringUTF(std::string& str) {
    // 长度前缀 = 协议 varint（纯 LEB128）
    uint32_t size = 0;
    ReadVarUInt32(size);

    // 合法性检查：size 为 0、或超 max_size()，均清空不抛异常
    // 避免 std::string::resize 抛 length_error("string too long") 导致 CallBackException
    if (size == 0 || (size_t)size > str.max_size()) {
        str.clear();
        return;
    }

    // 同 ReadByteSlice：以 Read() 的判空为准，避免 memcpy(dst, nullptr, n)
    const void* src = Read((size_t)size);
    if (!src) {
        str.clear();
        return;
    }

    str.resize(size);
    memcpy(&str[0], src, size);
}
std::string BinaryReader::ReadString()
{
    size_t length = ReadVarUInt();
    if (length == 0) {
        return std::string();
    }
    // 同上：越界时 Read() 返回 nullptr，绝不能拿去构造 std::string(nullptr, n)（UB）。
    const void* src = Read(length);
    if (!src) {
        return std::string();
    }
    return std::string((const char*)src, length);
}