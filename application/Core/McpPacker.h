#pragma once
//  McpPacker —— `.mcp` 打包器（C++ 实现）
//  真身：部署侧 `source/init.py` 的
//  ⚠ 三条易错契约（改动前先读真身）：
//    1. `marshal.dumps(code)` 的输出与**解释器版本强绑定** ⇒ `compile_py` 必须在
//       比较；用无符号比会把高位置 1 的 hash 排到后面，整表错位。

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <zlib.h>

#include "MCPHash.h"           // NeoXHash::StringIDLegacy（与真身 neox_hash 逐行一致）
#include "Rotor.h"             // Rotor（rotor.newrotor 的等价 C++ 实现）

namespace McpPackLogic {

// ------------------------------------------------------------------ 常量

// 真身 `MCPK_SIG = 0x4B50434D`（小端写出后为 'M''C''P''K'）
const uint32_t kMcpkSig = 0x4B50434Du;
// 真身 header 固定 24 字节：u32 sig + f64 timestamp + u32 dir_off + u32 file_off + u32 stream_off
const uint32_t kHeaderSize = 24;
// 真身 `LINK_TABLE_NAME = '_link.ilk'`
const char kLinkTableName[] = "_link.ilk";
// 真身 `CORE_MCP_NAME = 'vanilla.mcp'`
const char kCoreMcpName[] = "vanilla.mcp";

// ------------------------------------------------------------------ 基础工具

// 真身 `_to_signed32(v)`：把 32 位无符号按二进制补码重解释为有符号
inline int32_t ToSigned32(uint32_t v) {
    return v >= 0x80000000u
        ? static_cast<int32_t>(v - 0x100000000ull)
        : static_cast<int32_t>(v);
}

// 真身 `neox_hash(s)`：str 先 encode('utf-8')；空串返回 0。
inline uint32_t NeoxHash(const std::string& s) {
    return NeoXHash::StringIDLegacy(s.data(), static_cast<int>(s.size()));
}

// 真身 `_dir_basename(path)`：`path.replace('\\','/').rstrip('/')` 后取最后一段，
// 空结果回退 'source'。
inline std::string DirBaseName(const std::string& path) {
    std::string p = path;
    for (size_t i = 0; i < p.size(); ++i) if (p[i] == '\\') p[i] = '/';
    while (!p.empty() && p[p.size() - 1] == '/') p.erase(p.size() - 1);
    const std::string::size_type slash = p.rfind('/');
    const std::string base = (slash == std::string::npos) ? p : p.substr(slash + 1);
    return base.empty() ? std::string("source") : base;
}

// 真身 `_resolve_output_path(source_dir, output_path)`：
// 显式给了 output_path 就原样用；否则用 `<文件夹名>.mcp`（避免静默覆盖核心包）。
inline std::string ResolveOutputPath(const std::string& source_dir, const std::string& output_path) {
    if (!output_path.empty()) return output_path;
    return DirBaseName(source_dir) + ".mcp";
}

// 真身 `_default_cache_dir(source_dir)` = `cache/<basename>_bin`
inline std::string DefaultCacheDir(const std::string& source_dir) {
    return std::string("cache/") + DirBaseName(source_dir) + "_bin";
}

// 真身 `_compile_or_cache`：`mcs_rel = rel_py[:-3] + '.mcs'`
inline std::string McsRelFromRelPy(const std::string& rel_py) {
    if (rel_py.size() >= 3 && rel_py.compare(rel_py.size() - 3, 3, ".py") == 0)
        return rel_py.substr(0, rel_py.size() - 3) + ".mcs";
    return rel_py + ".mcs";
}

// 真身 `_init_rotor()` 的密钥（⚠ 与 `_mcp_init_rotor` 的三段常量**不同**）
inline const std::string& PackRotorKey() {
    static const std::string kKey = []() {
        const std::string dn = "jdh52ogodc3sk";
        const std::string dt = "=dsieq:";
        const std::string df = "|_o=2v3!\"+236";
        std::string t;
        for (int i = 0; i < 5; ++i) t += dn;                 // dn * 5
        for (int i = 0; i < 4; ++i) t += dt + dn + df;       // (dt+dn+df) * 4
        t += '#';
        t += '%';
        for (int i = 0; i < 4; ++i) t += dt;                 // dt * 4
        for (int i = 0; i < 6; ++i) t += df;                 // df * 6
        t += '*';
        t += '@';
        t += '-';
        return t;
    }();
    return kKey;
}

// 真身 `zlib.compress(data)`（level 默认 -1 = Z_DEFAULT_COMPRESSION）。
inline std::string ZlibCompressDefault(const std::string& data) {
    uLongf dest_len = compressBound(static_cast<uLong>(data.size()));
    std::string out;
    out.resize(static_cast<size_t>(dest_len));
    const int rc = compress2(reinterpret_cast<Bytef*>(&out[0]), &dest_len,
                             reinterpret_cast<const Bytef*>(data.data()),
                             static_cast<uLong>(data.size()),
                             Z_DEFAULT_COMPRESSION);
    if (rc != Z_OK) return std::string();
    out.resize(static_cast<size_t>(dest_len));
    return out;
}

// 真身 `encode_redirect_mcs(marshal_data)`：
//   arr = bytearray(zlib.compress(marshal_data))
//   if len(arr) >= 4: arr[0..3] ^= LE32(1966019809)
inline std::string EncodeRedirectMcs(const std::string& marshal_data) {
    std::string arr = ZlibCompressDefault(marshal_data);
    if (arr.size() >= 4) {
        const uint32_t k = 1966019809u;
        for (int i = 0; i < 4; ++i) {
            arr[static_cast<size_t>(i)] = static_cast<char>(
                static_cast<unsigned char>(arr[static_cast<size_t>(i)]) ^
                static_cast<unsigned char>((k >> (8 * i)) & 0xFFu));
        }
    }
    return arr;
}

// 真身 `encode_mcs(marshal_data)`：
//   L = bytearray(marshal_data); L.reverse()
//   for i in range(min(130, len(L))): L[i] ^= 186
//   data = zlib.compress(bytes(L)); data = _rot.encrypt(data)
inline std::string EncodeMcs(const std::string& marshal_data) {
    std::string buf = marshal_data;
    std::reverse(buf.begin(), buf.end());
    const size_t n = buf.size() < 130 ? buf.size() : 130;
    for (size_t i = 0; i < n; ++i) {
        buf[i] = static_cast<char>(static_cast<unsigned char>(buf[i]) ^ 186u);
    }
    std::string data = ZlibCompressDefault(buf);
    if (data.empty()) return data;
    Rotor rot(PackRotorKey());
    return rot.encrypt(data);
}

// ------------------------------------------------------------------ 目录/文件表布局

struct DirEntryOut {
    int32_t  dir_id;   // <i
    uint32_t offset;   // <I：本目录文件条目在文件表中的起始字节偏移
    uint32_t count;    // <I：本目录的文件条目数
};

struct FileEntryOut {
    int32_t  file_id;     // <i
    uint32_t offset;      // <I：在 stream 中的字节偏移
    uint32_t length;      // <I：编码后长度
    uint32_t origin_len;  // <I：marshal 原始长度
};

struct Layout {
    std::vector<DirEntryOut>  dirs;
    std::vector<FileEntryOut> files;
    std::string               stream;      // 各文件编码数据按文件表顺序拼接
};

// 真身 `pack_mcp` 的编码结果 -> 目录表/文件表/stream。
// encoded 的每一项是 (mcs_rel, (enc_data, origin_len))。
//
// ⚠ 两张表都用**稳定排序**且排序键是 `_to_signed32(neox_hash(...))`（有符号）。
//   Python 的 list.sort 是稳定排序 ⇒ 键相同时保持插入序；这里用 std::stable_sort
//   保持同一语义。
inline Layout BuildLayout(const std::vector<std::pair<std::string, std::pair<std::string, uint32_t> > >& encoded) {
    // 1) 按 '/' 分组（保持首次出现序，与真身 dict 的插入序同语义）
    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::pair<std::string, uint32_t> > > > > groups;
    for (size_t i = 0; i < encoded.size(); ++i) {
        const std::string& mcs_path = encoded[i].first;
        const std::string::size_type slash = mcs_path.rfind('/');
        const std::string dir_path = (slash == std::string::npos) ? std::string() : mcs_path.substr(0, slash);
        const std::string filename = (slash == std::string::npos) ? mcs_path : mcs_path.substr(slash + 1);

        size_t gi = groups.size();
        for (size_t k = 0; k < groups.size(); ++k) {
            if (groups[k].first == dir_path) { gi = k; break; }
        }
        if (gi == groups.size()) {
            groups.push_back(std::make_pair(dir_path, std::vector<std::pair<std::string, std::pair<std::string, uint32_t> > >()));
        }
        groups[gi].second.push_back(std::make_pair(filename, encoded[i].second));
    }

    // 2) 目录级排序键：非空目录取 hash，空目录固定 0（真身 `if dir_path else 0`）
    std::vector<std::pair<int32_t, size_t> > dir_order;   // (signed_hash, group_index)
    for (size_t k = 0; k < groups.size(); ++k) {
        const int32_t dh = groups[k].first.empty()
            ? 0
            : ToSigned32(NeoxHash(groups[k].first));
        dir_order.push_back(std::make_pair(dh, k));
    }
    std::stable_sort(dir_order.begin(), dir_order.end(),
                     [](const std::pair<int32_t, size_t>& a, const std::pair<int32_t, size_t>& b) {
                         return a.first < b.first;
                     });

    // 3) 逐目录产出
    Layout out;
    uint32_t fe_offset = 0;      // 文件条目表内的字节偏移（每条 16 字节）
    uint32_t stream_offset = 0;
    for (size_t d = 0; d < dir_order.size(); ++d) {
        const int32_t dir_id = dir_order[d].first;
        const std::vector<std::pair<std::string, std::pair<std::string, uint32_t> > >& group =
            groups[dir_order[d].second].second;

        std::vector<std::pair<int32_t, std::pair<std::string, uint32_t> > > file_items;
        for (size_t i = 0; i < group.size(); ++i) {
            file_items.push_back(std::make_pair(ToSigned32(NeoxHash(group[i].first)),
                                                group[i].second));
        }
        std::stable_sort(file_items.begin(), file_items.end(),
                         [](const std::pair<int32_t, std::pair<std::string, uint32_t> >& a,
                            const std::pair<int32_t, std::pair<std::string, uint32_t> >& b) {
                             return a.first < b.first;
                         });

        DirEntryOut de;
        de.dir_id = dir_id;
        de.offset = fe_offset;
        de.count = static_cast<uint32_t>(file_items.size());
        out.dirs.push_back(de);

        for (size_t i = 0; i < file_items.size(); ++i) {
            FileEntryOut fe;
            fe.file_id = file_items[i].first;
            fe.offset = stream_offset;
            fe.length = static_cast<uint32_t>(file_items[i].second.first.size());
            fe.origin_len = file_items[i].second.second;
            out.files.push_back(fe);
            out.stream += file_items[i].second.first;
            stream_offset += fe.length;
        }
        fe_offset += static_cast<uint32_t>(file_items.size()) * 16u;
    }
    return out;
}

// 小端追加工具
inline void PutU32(std::string& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFFu));
}
inline void PutI32(std::string& out, int32_t v) {
    PutU32(out, static_cast<uint32_t>(v));
}
inline void PutF64(std::string& out, double v) {
    uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(v), "double must be 64-bit");
    std::memcpy(&bits, &v, sizeof(bits));
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((bits >> (8 * i)) & 0xFFu));
}

// 真身 `pack_mcp` 的写出部分（header + 目录表 + 文件表 + stream）。
// timestamp 由调用方给（真身是 `_time.time()`），这样对照实验可以对齐同一个值。
inline std::string BuildMcpBytes(const Layout& layout,
                                 const std::string& sign,
                                 double timestamp) {
    const uint32_t sign_size = static_cast<uint32_t>(sign.size());
    const uint32_t dir_table_off = kHeaderSize + sign_size;
    const uint32_t dir_table_size = static_cast<uint32_t>(layout.dirs.size()) * 12u;
    const uint32_t file_table_off = dir_table_off + dir_table_size;
    const uint32_t file_table_size = static_cast<uint32_t>(layout.files.size()) * 16u;
    const uint32_t stream_off = file_table_off + file_table_size;

    std::string out;
    out.reserve(stream_off + layout.stream.size());

    PutU32(out, kMcpkSig);
    PutF64(out, timestamp);
    PutU32(out, dir_table_off);
    PutU32(out, file_table_off);
    PutU32(out, stream_off);

    out += sign;

    for (size_t i = 0; i < layout.dirs.size(); ++i) {
        PutI32(out, layout.dirs[i].dir_id);
        PutU32(out, layout.dirs[i].offset);
        PutU32(out, layout.dirs[i].count);
    }
    for (size_t i = 0; i < layout.files.size(); ++i) {
        PutI32(out, layout.files[i].file_id);
        PutU32(out, layout.files[i].offset);
        PutU32(out, layout.files[i].length);
        PutU32(out, layout.files[i].origin_len);
    }
    out += layout.stream;
    return out;
}

} // namespace McpPackLogic

//  IO 层（CPython + 文件系统），实现在 Core/McpPacker.cpp
namespace McpPacker {

// `PackFromMarshaled` 的输入单元。
// 把 compile 与后续编码/布局拆开，是为了让对照实验能喂**真身产出的 marshal 字节**，
// 从而在「不跨解释器版本比较 marshal 生成」的前提下逐字节比对最终 .mcp。
struct PackInput {
    std::string rel_py;             // 相对 source_dir，正斜杠
    std::string marshal_data;       // marshal.dumps(code) 的结果（未命中缓存时填）
    std::string cached_encoded;     // 非空 ⇒ 命中增量缓存，直接使用
    uint32_t    cached_origin_len;  // 缓存命中时的 origin_len（来自链接表）

    PackInput() : cached_origin_len(0) {}
};

// 真身 `_compile_or_cache` + `pack_mcp` 的编码/布局部分：
// 给定 marshal（或缓存编码）与 sign，产出完整 .mcp 字节。
// 编码器按 `rel_py == 'redirect.py'` 选择（真身同款）。
//
// ⚠ 本函数不含任何 CPython 调用（编码走 zlib+Rotor，布局走 McpPackLogic），
//   因此**必须 inline 在头里**：对照实验才能在不链接 Python 的前提下逐字节比对
//   「编码 + 布局 + 二进制写出」这段真身的产物。
inline std::string PackFromMarshaled(const std::vector<PackInput>& files,
                                     const std::string& sign,
                                     double timestamp) {
    std::vector<std::pair<std::string, std::pair<std::string, uint32_t> > > encoded;
    for (size_t i = 0; i < files.size(); ++i) {
        const std::string& rel_py = files[i].rel_py;
        const std::string mcs_rel = McpPackLogic::McsRelFromRelPy(rel_py);

        std::string enc;
        uint32_t origin_len = 0;
        if (!files[i].cached_encoded.empty()) {
            enc = files[i].cached_encoded;                 // 缓存命中：直接用增量缓存
            origin_len = files[i].cached_origin_len;
        } else {
            enc = (rel_py == "redirect.py")
                ? McpPackLogic::EncodeRedirectMcs(files[i].marshal_data)
                : McpPackLogic::EncodeMcs(files[i].marshal_data);
            origin_len = static_cast<uint32_t>(files[i].marshal_data.size());
            if (enc.empty()) return std::string();
        }
        encoded.push_back(std::make_pair(mcs_rel, std::make_pair(enc, origin_len)));
    }
    if (encoded.empty()) return std::string();

    const McpPackLogic::Layout layout = McpPackLogic::BuildLayout(encoded);
    return McpPackLogic::BuildMcpBytes(layout, sign, timestamp);
}

// 真身 `_do_mcp_compile(args)`：从命令行参数解析并执行打包。
// 返回进程退出码（0 成功 / 1 失败），与真身 `sys.exit(0 if ok else 1)` 一致。
// argv 为完整命令行（argv[0] 是程序名），其中必须含 "mcp_compile"。
// **必须已持有 GIL**（内部要调 compile()/marshal）。
int RunFromCommandLine(const std::vector<std::string>& argv);

} // namespace McpPacker
