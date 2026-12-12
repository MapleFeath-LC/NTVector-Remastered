#include "MCPFileSystem.h"
#include "Crypto/BitRotate.h"   // bits::load_le32
#include <algorithm>
#include <cstring>
#include <cstdint>

// MCP 存档里的每个标量字段都按**小端**落盘：写入侧 Core/McpPacker.h 的 PutU32/PutI32 是
// 逐字节 (v >> (8*i)) & 0xFF，PutF64 先取 64 位位模式再逐字节小端写出。
// 原先这里直接 fread 到结构体上（fread(&header, 0x18, 1, fp) 再比 signature），有两个问题：
//   1) 大端主机上 signature 会被读成 0x4D43504B，整个存档被判 Invalid file format；
//   2) 无论主机字节序，都隐含依赖「这三个结构体没有填充字节」这一编译器相关的契约
//      （当前恰好是 6x4B / 4x4B / 3x4B，但任何一次字段类型调整都会静默错位）。
// 改为逐字段显式小端解码后，小端主机上的结果与原先逐位相同（vanilla.mcp 字节不变）。
namespace {

constexpr std::size_t kMCPHeaderBytes = 0x18;   // u32 signature + f64 timestamp + 4x u32
constexpr std::size_t kMCPDirEntryBytes = 12;   // i32 dir_id + u32 offset + u32 count
constexpr std::size_t kMCPFileEntryBytes = 16;  // i32 file_id + u32 offset + u32 length + u32 origin_len

// 实现已收敛到 Crypto/BitRotate.h 的 bits::load_le32（原本项目里这段
// 4 字节小端组装有四份逐 token 等价的副本）。
inline uint32_t ReadU32LE(const unsigned char* p) { return bits::load_le32(p); }

inline int32_t ReadI32LE(const unsigned char* p) {
    const uint32_t u = ReadU32LE(p);
    int32_t v = 0;
    // 位模式重解释（不是字节重排）：字节已在 ReadU32LE 里按小端组装回主机值。
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

inline double ReadF64LE(const unsigned char* p) {
    const uint64_t bits = (uint64_t)ReadU32LE(p) | ((uint64_t)ReadU32LE(p + 4) << 32);
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

// fseek 的偏移参数是 long（Windows 上只有 32 位）：存档内的偏移都来自 u32 字段，
// 两者相加可能超过 2GiB，直接 fseek 会截断成错误位置。统一走 64 位接口。
inline bool SeekTo(FILE* fp, long long pos) {
#if defined(_WIN32)
    return _fseeki64(fp, pos, SEEK_SET) == 0;
#else
    return fseeko(fp, (off_t)pos, SEEK_SET) == 0;
#endif
}

} // namespace

MCPFileSystem::MCPFileSystem()
    : m_fp(nullptr)
    , m_file_size(0)
    , m_timestamp(0.0)
    , m_dir_table_offset(0)
    , m_file_table_offset(0)
    , m_stream_offset(0)
    , m_dir_table()
    , m_file_table()
{
}

MCPFileSystem::MCPFileSystem(const char* filename)
    : m_fp(nullptr)
    , m_file_size(0)
    , m_timestamp(0.0)
    , m_dir_table_offset(0)
    , m_file_table_offset(0)
    , m_stream_offset(0)
    , m_dir_table()
    , m_file_table()
{
    _Init(filename);
}

void MCPFileSystem::_Init(const char* filename) {
    // 打开MCP文件
    this->m_fp = fopen(filename, "rb");
    if (!this->m_fp) {
        printf("Failed to open file: %s\n", filename);
        if (this->m_fp) {
            fclose(this->m_fp);
            this->m_fp = nullptr;
        }
        return;
    }
    // 读取文件头
    // Real file length. Every offset in the MCP header comes from the file itself and is
    // untrusted: clamp every resize() with it, otherwise a malformed header makes resize()
    // ask for GBs and the bad_alloc crosses the Python C-API boundary (callers are
    // PythonRuntime::startUp and fopmodule load_mcp, both reachable from Python).
    {
        long long fsz = -1;
        if (fseek(this->m_fp, 0, SEEK_END) == 0) {
#if defined(_WIN32)
            fsz = _ftelli64(this->m_fp);
#else
            fsz = (long long)ftello(this->m_fp);
#endif
        }
        if (fsz < 0x18 || fseek(this->m_fp, 0, SEEK_SET) != 0) {
            puts("Invalid file format!");
            fclose(this->m_fp);
            this->m_fp = nullptr;
            return;
        }
        this->m_file_size = fsz;
    }

    // 先把 24 字节读成裸字节数组，再逐字段显式小端解码（不再把 raw 读进结构体）。
    unsigned char header_bytes[kMCPHeaderBytes];
    if (fread(header_bytes, 1, sizeof(header_bytes), this->m_fp) != sizeof(header_bytes)
        || ReadU32LE(header_bytes) != 0x4B50434D) { // "MCPK"
        puts("Invalid file format!");
        if (this->m_fp) {
            fclose(this->m_fp);
            this->m_fp = nullptr;
        }
        // Must return: the lines below would read header fields that were never filled in
        // (garbage offsets) and then call fseek(nullptr, ...) since m_fp was just closed.
        return;
    }

    // 解析头数据信息（偏移见 kMCPHeaderBytes 的布局说明）
    this->m_timestamp = ReadF64LE(header_bytes + 4);
    this->m_dir_table_offset = ReadU32LE(header_bytes + 12);
    this->m_file_table_offset = ReadU32LE(header_bytes + 16);
    this->m_stream_offset = ReadU32LE(header_bytes + 20);

    // 定位目录表并读取
    // Guard BEFORE the subtraction. Both offsets are unsigned, so a header with
    // file_table_offset < dir_table_offset wraps around to a huge entry count and
    // resize() would request GBs (bad_alloc escaping into Python).
    if (this->m_dir_table_offset > this->m_file_table_offset) {
        puts("Invalid dir table!");
        fclose(this->m_fp);
        this->m_fp = nullptr;
        return;
    }
    // 计算目录项数量 (文件表偏移 - 目录表偏移) / 12 (每个DirectoryEntry 12字节)
    // 用 kMCPDirEntryBytes 而不是 sizeof(DirectoryEntry)：后者会随字段/对齐变化，
    // 而线上布局是固定的 12 字节。
    size_t dir_entry_count = (this->m_file_table_offset - this->m_dir_table_offset) / kMCPDirEntryBytes;

    // Clamp against the real file length: the entry area must lie inside the file.
    if ((long long)this->m_dir_table_offset
        + (long long)dir_entry_count * (long long)kMCPDirEntryBytes > this->m_file_size) {
        puts("Invalid dir table!");
        fclose(this->m_fp);
        this->m_fp = nullptr;
        return;
    }

    // 定位目录表（64 位偏移，见 SeekTo 的说明）
    if (!SeekTo(this->m_fp, (long long)this->m_dir_table_offset)) {
        puts("Invalid dir table!");
        fclose(this->m_fp);
        this->m_fp = nullptr;
        return;
    }

    // 读取整个目录表到内存（先读裸字节再逐字段小端解码）
    // Short read = truncated archive; leaving the tail zero-filled would be sorted into
    // the table as bogus "dir_id 0" entries. Treat it as invalid instead.
    std::vector<unsigned char> dir_raw(dir_entry_count * kMCPDirEntryBytes);
    if (!dir_raw.empty()
        && fread(dir_raw.data(), 1, dir_raw.size(), this->m_fp) != dir_raw.size()) {
        puts("Invalid dir table!");
        fclose(this->m_fp);
        this->m_fp = nullptr;
        return;
    }
    this->m_dir_table.resize(dir_entry_count);
    for (size_t i = 0; i < dir_entry_count; ++i) {
        const unsigned char* p = dir_raw.data() + i * kMCPDirEntryBytes;
        // 布局: i32 dir_id | u32 offset | u32 count
        this->m_dir_table[i].dir_id = ReadI32LE(p);
        this->m_dir_table[i].offset = ReadU32LE(p + 4);
        this->m_dir_table[i].count = ReadU32LE(p + 8);
    }

    if (this->m_dir_table.empty()) {
        puts("Invalid directory table!");
        if (this->m_fp) {
            fclose(this->m_fp);
            this->m_fp = nullptr;
        }
        return;
    }

    std::sort(this->m_dir_table.begin(), this->m_dir_table.end(),
        [](const DirectoryEntry& a, const DirectoryEntry& b) {
            return a.dir_id < b.dir_id;
        });

    return;
}
bool MCPFileSystem::_PrepareFileEntries(int dir_id) {
    // m_fp == nullptr means the archive failed to open / failed header validation.
    // Callers (Open) degrade to "not found"; without this guard fseek(nullptr) crashes.
    if (!this->m_fp) return false;
    // 1. 在m_file_table中创建目录项（如果不存在）
    std::pair<std::map<int, std::vector<FileEntry>>::iterator, bool> result;
    result = m_file_table.insert(std::make_pair(dir_id, std::vector<FileEntry>()));

    if (!result.second) {
        // 目录已经存在，直接返回成功
        return true;
    }

    auto iter = result.first;

    // 二分查找目录
    auto dir_it = std::lower_bound(m_dir_table.begin(), m_dir_table.end(), dir_id,
        [](const DirectoryEntry& entry, int id) {
            return entry.dir_id < id;
        });

    if (dir_it == m_dir_table.end() || dir_it->dir_id != dir_id) {
        m_file_table.erase(iter);
        return false;
    }

    DirectoryEntry dir_iter = *dir_it;

    // 3. 定位文件表并排序读取文件条目
    // 全程用 64 位算：m_file_table_offset 与 dir_iter.offset 都是存档里的 u32，原先
    // uint32_t file_table_pos = m_file_table_offset + dir_iter.offset; 会无符号回绕
    // （两者之和超过 4GiB 时绕成一个小值），回绕后恰好落在文件内，下面的夹紧判据就会通过，
    // 随后 fseek 到错误位置把随机字节当成 FileEntry 解出来。
    const long long file_table_pos = (long long)m_file_table_offset + (long long)dir_iter.offset;
    // count / offset come from the archive (untrusted): clamp against the real file
    // length before resize(), see the note in _Init.
    if (file_table_pos
        + (long long)dir_iter.count * (long long)kMCPFileEntryBytes > this->m_file_size) {
        m_file_table.erase(iter);
        return false;
    }

    // 定位到该目录的文件条目区（64 位偏移，见 SeekTo 的说明）
    if (!SeekTo(m_fp, file_table_pos)) {
        m_file_table.erase(iter);
        return false;
    }

    // 4/5. 读取文件条目数据（先读裸字节再逐字段小端解码）
    // Short read = truncated archive; a zero-filled tail would be sorted in as
    // bogus "file_id 0" entries.
    std::vector<unsigned char> raw((size_t)dir_iter.count * kMCPFileEntryBytes);
    if (!raw.empty() && fread(raw.data(), 1, raw.size(), m_fp) != raw.size()) {
        m_file_table.erase(iter);
        return false;
    }
    std::vector<FileEntry>& file_entries = iter->second;
    file_entries.resize(dir_iter.count);
    for (size_t i = 0; i < file_entries.size(); ++i) {
        const unsigned char* p = raw.data() + i * kMCPFileEntryBytes;
        // 布局: i32 file_id | u32 offset | u32 length | u32 origin_len
        file_entries[i].file_id = ReadI32LE(p);
        file_entries[i].offset = ReadU32LE(p + 4);
        file_entries[i].length = ReadU32LE(p + 8);
        file_entries[i].origin_len = ReadU32LE(p + 12);
    }

    std::sort(file_entries.begin(), file_entries.end(),
        [](const FileEntry& a, const FileEntry& b) {
            return a.file_id < b.file_id;
        });

    return true;
}

// 返回类型不加 const：`const std::vector<uint8_t>` 会**阻止调用方移动构造**
// （C++11 起 const 返回值为反模式），去掉后 `auto v = Open(...)` 可走 move / NRVO。
std::vector<uint8_t> MCPFileSystem::Open(const char* filename) {
    // Archive unusable (file missing, bad header, out-of-range table) => degrade to
    // "not found". Without this guard the code below reaches fseek(m_fp, ...) with
    // m_fp == nullptr, which crashes instead of logging and continuing: that is
    // exactly the vanilla.mcp-missing case on a deployment where the asset was not
    // shipped and the intended behaviour is a single log line plus a fallback.
    if (!this->m_fp || !filename) {
        return std::vector<uint8_t>();
    }
    // 1. 处理路径与文件名
    // The archive is POSIX-style internally, but callers (openFile / load_mcp) may hand
    // over a Windows-style path. Recognising only '/' treats "a\\b.py" as one file name
    // (directory hash degrades to root 0) and it can never be found.
    const char* slash_pos = strrchr(filename, '/');
    const char* backslash_pos = strrchr(filename, '\\');
    if (!slash_pos || (backslash_pos && backslash_pos > slash_pos)) {
        slash_pos = backslash_pos;
    }
    const char* pure_filename = filename;
    int dir_hash = 0;  // 0表示根目录

    if (slash_pos) {
        // 计算目录部分的哈希
        dir_hash = NeoXHash::StringIDLegacy(filename, (int)(slash_pos - filename));
        pure_filename = slash_pos + 1;
    }

    // 2. 在哈希表中查找目录节点
    auto dir_iter = m_file_table.find(dir_hash);
    if (dir_iter == m_file_table.end()) {
        // 目录未加载，动态加载
        if (!_PrepareFileEntries(dir_hash)) {
            return std::vector<uint8_t>();
        }
        dir_iter = m_file_table.find(dir_hash);
        if (dir_iter == m_file_table.end()) {
            return std::vector<uint8_t>();
        }
    }

    // 3. 计算文件名的哈希
    int file_hash = NeoXHash::StringIDLegacy(pure_filename, (int)strlen(pure_filename));
    // 二分查找文件
    std::vector<FileEntry>& file_list = dir_iter->second;

    auto file_it = std::lower_bound(file_list.begin(), file_list.end(), file_hash,
        [](const FileEntry& entry, int id) {
            return entry.file_id < id;
        });

    if (file_it == file_list.end() || file_it->file_id != file_hash) {
        return std::vector<uint8_t>();
    }

    const FileEntry& first = *file_it;
    

    // 5. 构建MCPFile对象
    std::vector<uint8_t> file;

    // 6. 调整缓冲区大小并读取文件数据
    // first.length / first.offset come from the archive: check them against the real
    // file length before resize(). An out-of-range length makes resize() ask for GBs
    // (bad_alloc escaping into Python), while an out-of-range offset makes fread return
    // nothing and leaves an all-zero buffer that callers would treat as script data.
    const long long entry_end = (long long)first.offset
        + (long long)this->m_stream_offset + (long long)first.length;
    if (first.length == 0 || entry_end > this->m_file_size) {
        return std::vector<uint8_t>();
    }

    file.resize(first.length);

    // 7. 从NPK流读取数据
    // 数据段偏移同样是 u32 + u32：先按 64 位算，再交给 SeekTo（fseek 的 long 只有 32 位）。
    const long long data_pos = (long long)first.offset + (long long)m_stream_offset;
    if (!SeekTo(m_fp, data_pos)) {
        return std::vector<uint8_t>();
    }
    // Truncated archive: report "not found" rather than handing half a buffer to the
    // caller, which would feed it to the XOR + zlib + marshal path.
    if (fread(file.data(), 1, first.length, m_fp) != first.length) {
        return std::vector<uint8_t>();
    }

    return file;
}
