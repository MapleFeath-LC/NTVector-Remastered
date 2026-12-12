#include "McpPacker.h"

#include <Python.h>
#include <marshal.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

#include "Logger.h"
#include "MsgPackCompat.h"      // 根 shim -> Core/MsgPackCompat.h（链接表读写）

namespace fs = std::filesystem;

namespace {

// 读整个文件为字节串（真身 `open(path,'rb').read()`）
bool ReadFileBytes(const std::string& path, std::string& out) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    char buf[8192];
    size_t n = 0;
    out.clear();
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) out.append(buf, n);
    std::fclose(fp);
    return true;
}

// 读源码为文本。
// ⚠ 真身 `open(src_path, 'r')` 用的是 **locale** 编码；本工程的部署面是安卓
//   （默认 UTF-8）与 Windows（源码按 UTF-8 存放），因此固定按 UTF-8 读。
//   真身自身在非 UTF-8 locale 的 Windows 上会读出乱码 —— 那是真身的 locale 缺陷，
//   不作为复刻目标。
bool ReadSourceUtf8(const std::string& path, std::string& out) {
    return ReadFileBytes(path, out);
}

// 真身 `compile(source, rel_path, 'exec')` + `marshal.dumps(code)` 的 C 等价物。
// `compile()` 内建就是 Py_CompileString，`marshal.dumps` 就是
// PyMarshal_WriteObjectToString，两者是同一套 CPython 入口，
// 因此输出与「同版本解释器里跑 Python 代码」逐字节一致。
bool CompilePy(const std::string& src_path, const std::string& rel_path, std::string& marshal_out) {
    std::string source;
    if (!ReadSourceUtf8(src_path, source)) {
        LOG(LOG_ERROR, "[McpPacker] cannot read source: ", src_path);
        return false;
    }
    PyObject* code = Py_CompileString(source.c_str(), rel_path.c_str(), Py_file_input);
    if (!code) {
        LOG(LOG_ERROR, "[McpPacker] compile FAILED: ", rel_path);
        PyErr_Print();
        return false;
    }
    PyObject* bytes = PyMarshal_WriteObjectToString(code, Py_MARSHAL_VERSION);
    Py_DECREF(code);
    if (!bytes) {
        PyErr_Print();
        return false;
    }
    char* buf = nullptr;
    Py_ssize_t len = 0;
    if (PyBytes_AsStringAndSize(bytes, &buf, &len) != 0) {
        Py_DECREF(bytes);
        PyErr_Clear();
        return false;
    }
    marshal_out.assign(buf, static_cast<size_t>(len));
    Py_DECREF(bytes);
    return true;
}

// 源文件 mtime，单位=**unix 秒**（与真身 `os.path.getmtime` 同口径，链接表才能互认）。
// ⚠ `fs::file_time_type` 的 epoch 是**实现定义**的（MSVC 上是 1601-01-01），
//    绝不能拿 `time_since_epoch()` 直接当 unix 秒用。C++20 的 clock_cast 负责换算；
//    没有它时（C++17 语法检查通道）退化为原始计数 —— 只影响缓存命中率，
//    不影响 .mcp 产物字节（该通道不跑打包）。
double FileMtimeUnixSeconds(const fs::path& p) {
    std::error_code ec;
    const fs::file_time_type t = fs::last_write_time(p, ec);
    if (ec) return 0.0;
#if defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L
    const std::chrono::system_clock::time_point sys =
        std::chrono::clock_cast<std::chrono::system_clock>(t);
    return std::chrono::duration<double>(sys.time_since_epoch()).count();
#else
    return std::chrono::duration<double>(t.time_since_epoch()).count();
#endif
}

// ---------------------------------------------------------------- 链接表 (.ilk)
// 真身结构：umsgpack 打包的 `{ mcs_rel: [origin_len, src_mtime] }`

bool LoadLinkTable(const std::string& cache_dir, std::string& raw) {
    const std::string path = cache_dir + "/" + McpPackLogic::kLinkTableName;
    return ReadFileBytes(path, raw);
}

bool SaveLinkTable(const std::string& cache_dir, const std::string& raw) {
    const std::string path = cache_dir + "/" + McpPackLogic::kLinkTableName;
    std::error_code ec;
    fs::create_directories(fs::path(cache_dir), ec);
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) {
        LOG(LOG_WARN, "[McpPacker] link table write failed: ", path);
        return false;
    }
    if (!raw.empty()) std::fwrite(raw.data(), 1, raw.size(), fp);
    std::fclose(fp);
    return true;
}

// 把 `{ mcs_rel: [origin_len, mtime] }` 序列化成 umsgpack（compatibility=True 口径）
std::string PackLinkTable(const std::vector<std::pair<std::string, std::pair<uint32_t, double> > >& entries) {
    MpValue root = MpValue::make_map();
    for (size_t i = 0; i < entries.size(); ++i) {
        MpValue arr = MpValue::make_array();
        arr.push(MpValue::make_int(static_cast<int64_t>(entries[i].second.first)));
        arr.push(MpValue::make_double(entries[i].second.second));
        root.set(MpValue::make_str(entries[i].first), arr);
    }
    return mp_pack(root);
}

// 反序列化链接表；失败返回空表（真身 `_load_link_table` 的 except -> {}）
void UnpackLinkTable(const std::string& raw,
                     std::vector<std::pair<std::string, std::pair<uint32_t, double> > >& out) {
    out.clear();
    if (raw.empty()) return;
    MpValue root;
    if (!mp_unpack(raw, root) || !root.is_map()) return;
    for (size_t i = 0; i < root.map.size(); ++i) {
        const MpValue& k = root.map[i].first;
        const MpValue& v = root.map[i].second;
        if (!k.is_str() || !v.is_array() || v.arr.size() < 2) continue;
        const uint32_t origin_len = static_cast<uint32_t>(
            v.arr[0].type == MpValue::INT ? v.arr[0].i : 0);
        const double mt = (v.arr[1].type == MpValue::DOUBLE)
            ? v.arr[1].d
            : (v.arr[1].type == MpValue::INT ? static_cast<double>(v.arr[1].i) : 0.0);
        out.push_back(std::make_pair(k.s, std::make_pair(origin_len, mt)));
    }
}

} // namespace

namespace McpPacker {

int RunFromCommandLine(const std::vector<std::string>& argv) {
    PyGILState_STATE gil = PyGILState_Ensure();

    // ---- 真身 `_do_mcp_compile` 的参数解析 ----
    std::string source_dir;
    std::string output_path;
    std::string sign;
    std::string cache_dir;
    bool force_rebuild = false;

    std::vector<std::string> rest;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (argv[i] == "mcp_compile") {
            rest.assign(argv.begin() + static_cast<long>(i) + 1, argv.end());
            break;
        }
    }

    std::vector<std::string> positional;
    size_t i = 0;
    while (i < rest.size()) {
        if (rest[i] == "--sign" && i + 1 < rest.size()) {
            sign = rest[i + 1];
            i += 2;
        } else if (rest[i] == "--sign_file" && i + 1 < rest.size()) {
            if (!ReadFileBytes(rest[i + 1], sign)) {
                LOG(LOG_ERROR, "[McpPacker] cannot read sign_file: ", rest[i + 1]);
                PyGILState_Release(gil);
                return 1;
            }
            i += 2;
        } else if (rest[i] == "--cache_dir" && i + 1 < rest.size()) {
            cache_dir = rest[i + 1];
            i += 2;
        } else if (rest[i] == "--rebuild" || rest[i] == "--no_cache") {
            force_rebuild = true;
            i += 1;
        } else {
            positional.push_back(rest[i]);
            i += 1;
        }
    }

    if (positional.size() >= 2) {
        source_dir = positional[0];
        output_path = positional[1];
    } else if (positional.size() == 1) {
        source_dir = positional[0];
    }
    if (source_dir.empty()) source_dir = "source";
    output_path = McpPackLogic::ResolveOutputPath(source_dir, output_path);

    LOG(LOG_INFO, "[McpPacker] mcp_compile: ", source_dir, " -> ", output_path);

    // ---- 真身 `pack_mcp` ----
    std::error_code ec;
    const fs::path src_root = fs::absolute(fs::path(source_dir), ec);
    const std::string src_abs = ec ? source_dir : src_root.lexically_normal().string();
    if (!fs::is_directory(fs::path(src_abs), ec)) {
        LOG(LOG_ERROR, "[McpPacker] not a directory: ", src_abs);
        PyGILState_Release(gil);
        return 1;
    }
    if (cache_dir.empty()) cache_dir = McpPackLogic::DefaultCacheDir(src_abs);

    std::vector<std::pair<std::string, std::string> > py_files;   // (rel_py, full)
    {
        std::error_code wec;
        fs::recursive_directory_iterator it(fs::path(src_abs), wec);
        const fs::recursive_directory_iterator end;
        for (; !wec && it != end; it.increment(wec)) {
            std::error_code fec;
            if (!it->is_regular_file(fec) || fec) continue;
            const std::string name = it->path().filename().string();
            if (name.size() < 3 || name.compare(name.size() - 3, 3, ".py") != 0) continue;
            // rel：相对 source_dir 的**目录**部分 + 文件名（正斜杠域，与真身一致）
            fs::path rel = it->path().lexically_relative(fs::path(src_abs));
            std::string rel_s = rel.generic_string();
            py_files.push_back(std::make_pair(rel_s, it->path().string()));
        }
    }
    // ⚠ 真身按 os.walk 序；这里显式排序换取确定性。排序只影响分组插入序，
    //   而两张表最终按 neox_hash 稳定排序 ⇒ 只要 hash 不冲突，字节输出与遍历序无关。
    std::sort(py_files.begin(), py_files.end());

    if (py_files.empty()) {
        LOG(LOG_ERROR, "[McpPacker] no .py files in ", src_abs);
        PyGILState_Release(gil);
        return 1;
    }
    bool has_redirect = false;
    for (size_t k = 0; k < py_files.size(); ++k) {
        if (py_files[k].first == "redirect.py") { has_redirect = true; break; }
    }
    if (!has_redirect) {
        LOG(LOG_ERROR, "[McpPacker] redirect.py not found (required)");
        PyGILState_Release(gil);
        return 1;
    }

    // ---- 链接表（增量缓存） ----
    std::vector<std::pair<std::string, std::pair<uint32_t, double> > > link_table;
    if (!force_rebuild) {
        std::string raw;
        if (LoadLinkTable(cache_dir, raw)) UnpackLinkTable(raw, link_table);
    }

    LOG(LOG_INFO, "[McpPacker] compiling ", py_files.size(), " files (cache: ", cache_dir, ")...");

    std::vector<PackInput> inputs;
    int cache_hits = 0;
    bool compile_failed = false;
    for (size_t k = 0; k < py_files.size(); ++k) {
        const std::string& rel_py = py_files[k].first;
        const std::string& full = py_files[k].second;
        const std::string mcs_rel = McpPackLogic::McsRelFromRelPy(rel_py);

        const double src_mtime = FileMtimeUnixSeconds(fs::path(full));
        const std::string cache_path = cache_dir + "/" + mcs_rel;

        bool from_cache = false;
        std::string cached_encoded;
        uint32_t cached_origin = 0;
        if (!force_rebuild) {
            std::error_code cec;
            if (fs::exists(fs::path(cache_path), cec) && !cec) {
                for (size_t e = 0; e < link_table.size(); ++e) {
                    if (link_table[e].first == mcs_rel && link_table[e].second.second == src_mtime) {
                        if (ReadFileBytes(cache_path, cached_encoded) && !cached_encoded.empty()) {
                            cached_origin = link_table[e].second.first;
                            from_cache = true;
                        }
                        break;
                    }
                }
            }
        }

        PackInput in;
        in.rel_py = rel_py;
        if (from_cache) {
            in.cached_encoded = cached_encoded;
            in.cached_origin_len = cached_origin;
            ++cache_hits;
        } else {
            if (!CompilePy(full, rel_py, in.marshal_data)) {
                LOG(LOG_ERROR, "[McpPacker] COMPILE FAILED: ", rel_py);
                compile_failed = true;
                break;
            }
            // 写缓存 + 更新链接表
            const std::string enc = (rel_py == "redirect.py")
                ? McpPackLogic::EncodeRedirectMcs(in.marshal_data)
                : McpPackLogic::EncodeMcs(in.marshal_data);
            if (!enc.empty()) {
                std::error_code dc;
                const fs::path cp(cache_path);
                if (cp.has_parent_path()) fs::create_directories(cp.parent_path(), dc);
                FILE* cf = std::fopen(cache_path.c_str(), "wb");
                if (cf) {
                    std::fwrite(enc.data(), 1, enc.size(), cf);
                    std::fclose(cf);
                    bool found = false;
                    for (size_t e = 0; e < link_table.size(); ++e) {
                        if (link_table[e].first == mcs_rel) {
                            link_table[e].second = std::make_pair(
                                static_cast<uint32_t>(in.marshal_data.size()), src_mtime);
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        link_table.push_back(std::make_pair(mcs_rel, std::make_pair(
                            static_cast<uint32_t>(in.marshal_data.size()), src_mtime)));
                    }
                } else {
                    LOG(LOG_WARN, "[McpPacker] cache write failed: ", mcs_rel);
                }
            }
        }
        inputs.push_back(in);
        LOG(LOG_INFO, "[McpPacker]   ", rel_py, " -> ", mcs_rel, " (",
            in.cached_encoded.empty() ? in.marshal_data.size() : in.cached_encoded.size(),
            " bytes", from_cache ? " [cached]" : "", ")");
    }

    if (compile_failed) {
        PyGILState_Release(gil);
        return 1;
    }

    // ---- 剔除已删除源文件的陈旧条目，写回链接表 ----
    {
        std::vector<std::pair<std::string, std::pair<uint32_t, double> > > live;
        for (size_t e = 0; e < link_table.size(); ++e) {
            bool keep = false;
            for (size_t k = 0; k < py_files.size(); ++k) {
                if (McpPackLogic::McsRelFromRelPy(py_files[k].first) == link_table[e].first) {
                    keep = true;
                    break;
                }
            }
            if (keep) live.push_back(link_table[e]);
        }
        SaveLinkTable(cache_dir, PackLinkTable(live));
    }

    LOG(LOG_INFO, "[McpPacker] compile done: ", cache_hits, " cached / ",
        static_cast<long long>(py_files.size()) - cache_hits, " recompiled");

    // 时间戳：真身用 `_time.time()`（unix 秒）
    const double now = static_cast<double>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()) / 1000.0;

    const std::string out_bytes = PackFromMarshaled(inputs, sign, now);
    if (out_bytes.empty()) {
        LOG(LOG_ERROR, "[McpPacker] no files compiled successfully");
        PyGILState_Release(gil);
        return 1;
    }

    FILE* of = std::fopen(output_path.c_str(), "wb");
    if (!of) {
        LOG(LOG_ERROR, "[McpPacker] cannot open output: ", output_path);
        PyGILState_Release(gil);
        return 1;
    }
    std::fwrite(out_bytes.data(), 1, out_bytes.size(), of);
    std::fclose(of);

    LOG(LOG_INFO, "[McpPacker] output: ", output_path, " (", out_bytes.size(), " bytes)");
    if (!sign.empty()) LOG(LOG_INFO, "[McpPacker] sign: ", sign.size(), " bytes");

    PyGILState_Release(gil);
    return 0;
}

} // namespace McpPacker
