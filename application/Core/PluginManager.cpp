#include "PluginManager.h"

#include <Python.h>

#include "GilGuard.h"            // 非 Python 线程调 CPython C API 的 RAII GIL 卫兵

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <vector>

#include "ConfigLoader.h"        // ConfigLoader::use_mcp（engine.get_mcp_load_config 的真身来源）
#include "Logger.h"
#include "Py3Compat.h"           // PyTextFromUtf8
#include "PathUtf8.h"           // PathToUtf8 / PathFromUtf8
#include "StartupParams.h"       // Params::plugin_dir
#include "TimeUtils.h"           // NowMs()：全工程唯一的单调时钟实现
#include "engine_wrapper.h"      // PythonEventEngine

namespace fs = std::filesystem;

// 纯逻辑层（PluginLogic）全部 inline 在 Core/PluginManager.h —— 这样
// tools/plugin_equiv_check.cpp 只需包含该头文件即可独立编译，
// 不必把 Python.h / ConfigLoader / engine_wrapper 一并拖进对照实验。

//  IO 薄壳
namespace PluginManager {

namespace {

std::vector<std::string>   g_loadedPlugins;          // 真身 `_loaded_plugins`
std::map<std::string, long long> g_fileMtimes;       // 真身 `_file_mtimes`（键 = 绝对路径）
std::atomic<bool>          g_watching(false);        // 真身 `_watching`
const int                  kWatcherIntervalMs = 1500; // 真身 `_time.sleep(1.5)`

// 节流策略与数据结构在 PluginLogic（Core/PluginManager.h）：
// 那一层无 Python、无文件系统，可由 tools/plugin_equiv_check.cpp 独立编译断言。
// 本文件只保留“实时钟 + 并发保护 + 落库”这三件 IO 薄壳。
std::mutex                                            g_reloadThrottleMutex;
std::map<std::string, PluginLogic::ReloadThrottleState> g_reloadThrottle;

// 节流用的「现在」：直接用全工程唯一的 timeutil::NowMs()（见 Core/TimeUtils.h）。
// 原来这里自己定义了一个全局 long long NowMs()，与 TimeUtils.h 的那份同名不同源，
// 别的 TU 若同时看到两者会出现「到底调的是哪个」的歧义。
using timeutil::NowMs;

// fs::path -> UTF-8（CPython C API、sys.modules、日志都按 UTF-8 解释）。
// Windows 下 path::string() 给的是 ACP/GBK 字节，含中文的插件目录名直接传进
// Python 会抛 UnicodeDecodeError（'utf-8' codec ... invalid start byte）。
// PathToUtf8 / PathFromUtf8 实现已收敛到 Core/PathUtf8.h（header-only），
// 与 Network/TanApi.cpp 共用同一份。本文件只引入别名。
using pathutf8::PathFromUtf8;
using pathutf8::PathToUtf8;

// 以二进制读方式打开路径。
// Windows 下 `path.string()` 会按 ACP 转窄字节，中文插件目录在非中文代码页的机器上
// 直接打不开；改用 _wfopen 走宽字符原始路径，绕开编码转换。
// 其它平台 path.string() 本身就是 UTF-8 字节，沿用 fopen。
FILE* OpenBinaryRead(const fs::path& p) {
#ifdef _WIN32
    return _wfopen(p.wstring().c_str(), L"rb");
#else
    return std::fopen(p.string().c_str(), "rb");
#endif
}

// 借用 sys.modules[name]；不存在返回 nullptr（不设异常）。
PyObject* BorrowModule(const char* name) {
    PyObject* modules = PyImport_GetModuleDict();   // 借用
    if (!modules) return nullptr;
    return PyDict_GetItemString(modules, name);     // 借用
}

long long FileMtimeNanos(const fs::path& p) {
    std::error_code ec;
    const fs::file_time_type t = fs::last_write_time(p, ec);
    if (ec) return 0;   // 取不到时间戳：记 0，与真身 OSError 分支「跳过该文件」的结果一致
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
}

// 宿主常驻模块的进程级缓存（口径同 CachedJsonLoads）。
//
// 「加载一个插件」这条链上会反复 `import python_compat`（on_plugin_loading /
// on_plugin_loaded 各一次）、`import engine`（注销/清理）、`import fop`（.mcp 路径）。
// PyImport_ImportModule 即便命中 sys.modules 也要查模块表、比对 spec、做引用计数；
// 缓存强引用后每次只剩一次 load。这三个模块由宿主自身安装/注册，不会被插件替换或
// 卸载，故无需失效机制；与 CachedJsonLoads 一样故意不在退出时释放。
//
// 返回**借用引用**（调用方不得 DECREF —— 与 PyImport_ImportModule 的「新引用」不同）。
PyObject* CachedHostModule(const char* name) {
    static PyObject* compat = nullptr;
    static PyObject* fop = nullptr;
    static PyObject* eng = nullptr;
    PyObject** slot = nullptr;
    if (std::strcmp(name, "python_compat") == 0) slot = &compat;
    else if (std::strcmp(name, "fop") == 0) slot = &fop;
    else if (std::strcmp(name, "engine") == 0) slot = &eng;
    if (!slot) return nullptr;
    if (*slot) return *slot;
    PyObject* mod = PyImport_ImportModule(name);
    if (!mod) { PyErr_Clear(); return nullptr; }   // 未部署兼容层：静默跳过（原语义）
    *slot = mod;                                   // 常驻强引用，故意不释放
    return *slot;
}

// 真身 `_call_plugin_uninit(name)`
void CallPluginUninit(const std::string& name) {
    PyObject* mod = BorrowModule(name.c_str());
    if (!mod) return;
    PyObject* fn = PyObject_GetAttrString(mod, "on_uninit");   // 新引用
    if (!fn) { PyErr_Clear(); return; }                        // hasattr 为假
    if (PyCallable_Check(fn)) {
        PyObject* r = PyObject_CallNoArgs(fn);
        if (!r) {
            LOG(LOG_ERROR, "[PluginManager] on_uninit failed: ", name);
            PyErr_Print();
        } else {
            Py_DECREF(r);
        }
    }
    Py_DECREF(fn);
}

// 真身 `if plugin_root not in sys.path: sys.path.insert(0, plugin_root)`
//
// 优化：`sys.path` 是解释器内置的列表，用 PySys_GetObject 直接取得**借用引用**，
// 省掉每个插件一次 `import sys` + 一次属性查找（原实现每次都走完整导入机制）。
void InsertSysPathFront(const std::string& p) {
    if (p.empty()) return;
    PyObject* path = PySys_GetObject("path");      // 借用，不要 DECREF
    if (!path) { PyErr_Clear(); return; }
    if (PyList_Check(path)) {
        PyObject* item = PyTextFromUtf8(p.c_str());
        if (item) {
            const int contains = PySequence_Contains(path, item);
            if (contains == 0) {
                if (PyList_Insert(path, 0, item) != 0) PyErr_Clear();
            } else if (contains < 0) {
                PyErr_Clear();
            }
            Py_DECREF(item);
        }
    }
}

// 真身 `_load_plugin_redirect(plugin_root)`：以
// `{'__name__': '__redirect__', '__file__': path}` 为全局字典 exec 该文件。
void LoadPluginRedirect(const std::string& plugin_root) {
    const fs::path redirect_path = PathFromUtf8(plugin_root) / "redirect.py";
    std::error_code ec;
    // 一次 stat 同时覆盖「存在」与「是普通文件」（原实现 exists + is_regular_file 各一次）。
    if (!fs::is_regular_file(redirect_path, ec)) return;

    std::string code;
    {
        FILE* fp = OpenBinaryRead(redirect_path);
        if (!fp) return;
        char buf[8192];
        size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) code.append(buf, n);
        std::fclose(fp);
    }
    if (code.empty()) return;

    PyObject* globals = PyDict_New();
    if (!globals) { PyErr_Clear(); return; }
    const std::string redirect_utf8 = PathToUtf8(redirect_path);
    PyObject* py_name = PyTextFromUtf8("__redirect__");
    PyObject* py_file = PyTextFromUtf8(redirect_utf8.c_str());
    if (py_name) { PyDict_SetItemString(globals, "__name__", py_name); Py_DECREF(py_name); }
    if (py_file) { PyDict_SetItemString(globals, "__file__", py_file); Py_DECREF(py_file); }

    PyObject* compiled = Py_CompileString(code.c_str(), redirect_utf8.c_str(), Py_file_input);
    if (compiled) {
        PyObject* r = PyEval_EvalCode(compiled, globals, globals);
        if (r) Py_DECREF(r);
        Py_DECREF(compiled);
    }
    if (PyErr_Occurred()) {
        LOG(LOG_WARN, "[PluginManager] redirect.py exec failed: ", plugin_root);
        PyErr_Print();
    }
    Py_DECREF(globals);
}

// 调 `fop.<method>(path)`（真身 `fop.new_mcp` / `fop.reload_mcp`）
void CallFop(const char* method, const std::string& path) {
    PyObject* fop = CachedHostModule("fop");   // 借用（见 CachedHostModule）
    if (!fop) return;
    PyObject* fn = PyObject_GetAttrString(fop, method);
    if (!fn) { PyErr_Clear(); return; }
    if (PyCallable_Check(fn)) {
        PyObject* arg = PyTextFromUtf8(path.c_str());
        if (arg) {
            PyObject* r = PyObject_CallFunctionObjArgs(fn, arg, nullptr);
            if (r) Py_DECREF(r); else PyErr_Print();
            Py_DECREF(arg);
        }
    }
    Py_DECREF(fn);
}

// 真身 `unload_plugin` / `reload_plugin` 的注销内核：遍历 engine.get_events_info()，
// 把 `__module__ == name` 的回调逐个 engine.unregister 掉。这里逐字复刻，但走公开
// API 而不是直接摸 engine.cpp 的处理表（含「回调无 __module__ 时视为不匹配」）。
// ⚠ 依赖 get_events_info() 返回回调对象而非地址整数（engine.cpp 已同步）；调用前须持 GIL。
int UnregisterModuleCallbacks(const std::string& name) {
    int removed = 0;
    PyObject* eng = CachedHostModule("engine");   // 借用（见 CachedHostModule）
    if (!eng) return 0;

    PyObject* info = PyObject_CallMethod(eng, "get_events_info", nullptr);
    if (!info) { PyErr_Clear(); return 0; }

    PyObject* ev_name = nullptr;
    PyObject* callbacks = nullptr;
    Py_ssize_t pos = 0;
    while (PyDict_Next(info, &pos, &ev_name, &callbacks)) {   // 两者都是借用引用
        if (!PyList_Check(callbacks)) continue;
        const Py_ssize_t n = PyList_GET_SIZE(callbacks);
        for (Py_ssize_t i = 0; i < n; ++i) {
            PyObject* cb = PyList_GET_ITEM(callbacks, i);      // 借用
            PyObject* mod = PyObject_GetAttrString(cb, "__module__");   // 新引用
            bool match = false;
            if (mod) {
                const char* s = PyUnicode_AsUTF8(mod);
                // 包本身 + **它的所有子模块**都要算命中：
                // 回调定义在 VQBuildImport/webui.py 时 __module__ 是
                // "VQBuildImport.webui"。旧实现只比 == name，这些回调在
                // 卸载/重载后仍挂在事件表上（持有旧模块的闭包与状态，重载后
                // 新旧两套回调同时被触发 —— 网页端口抢绑、重复发包都出自这里）。
                if (s) {
                    if (name == s) {
                        match = true;
                    } else {
                        const std::string prefix = name + ".";
                        if (std::strncmp(s, prefix.c_str(), prefix.size()) == 0) match = true;
                    }
                }
                Py_DECREF(mod);
            } else {
                PyErr_Clear();   // 等价真身 `getattr(cb, '__module__', None) is None`
            }
            if (match) {
                const char* ev = PyUnicode_AsUTF8(ev_name);
                if (ev) {
                    PyObject* r = PyObject_CallMethod(
                        eng, "unregister", "sO", const_cast<char*>(ev), cb);
                    if (r) { Py_DECREF(r); ++removed; }
                    else { PyErr_Clear(); }
                }
            }
        }
    }
    Py_DECREF(info);
    return removed;
}

// 调 `engine.<method>()`（无参）。用于 cleanup_user / clear_all_user_protocol_event。
void CallEngineNoArg(const char* method) {
    PyObject* eng = CachedHostModule("engine");   // 借用（见 CachedHostModule）
    if (!eng) return;
    PyObject* r = PyObject_CallMethod(eng, method, nullptr);
    if (r) Py_DECREF(r); else PyErr_Clear();
}

//  ToolDelta 兼容层钩子（python_compat）
// 这些调用只在 `python_compat` 已安装时生效；未部署兼容层时静默跳过，
// 因此 MCP / 旧版 Vector 插件路径完全不受影响。
void CallCompat(const char* func, PyObject* arg1, PyObject* arg2) {
    PyObject* mod = CachedHostModule("python_compat");   // 借用（见 CachedHostModule）
    if (!mod) return;
    PyObject* fn = PyObject_GetAttrString(mod, func);
    if (!fn) { PyErr_Clear(); return; }
    if (PyCallable_Check(fn)) {
        PyObject* r = nullptr;
        if (arg2) r = PyObject_CallFunctionObjArgs(fn, arg1, arg2, nullptr);
        else if (arg1) r = PyObject_CallFunctionObjArgs(fn, arg1, nullptr);
        else r = PyObject_CallObject(fn, nullptr);
        if (r) Py_DECREF(r); else PyErr_Print();
    }
    Py_DECREF(fn);
}

void CallCompatPluginLoading(const std::string& name, const std::string& root) {
    PyObject* py_name = PyTextFromUtf8(name.c_str());
    PyObject* py_root = PyTextFromUtf8(root.c_str());
    if (py_name) CallCompat("on_plugin_loading", py_name, py_root);
    if (py_name) Py_DECREF(py_name);
    if (py_root) Py_DECREF(py_root);
}

void CallCompatPluginEvent(const char* func, const std::string& name) {
    PyObject* py_name = PyTextFromUtf8(name.c_str());
    if (py_name) CallCompat(func, py_name, nullptr);
    if (py_name) Py_DECREF(py_name);
}

void CallCompatResetAll() {
    CallCompat("reset_all", nullptr, nullptr);
}

//  插件目录元数据（datas.json）
struct PluginMeta {
    bool enabled;
    std::string plugin_id;
    std::vector<std::string> pre_plugins;
    PluginMeta() : enabled(true) {}
};

struct PluginEntry {
    std::string name;        // 目录名 = 模块名
    std::string root;        // 插件根目录绝对路径
    PluginMeta meta;
    bool market_layout;      // true: <item>/__init__.py；false: <item>/<item>/__init__.py
    PluginEntry() : market_layout(false) {}
};

std::string ReadFileText(const fs::path& path) {
    std::string text;
    FILE* fp = OpenBinaryRead(path);
    if (!fp) return text;
    char buf[8192];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0) text.append(buf, n);
    std::fclose(fp);
    return text;
}

// `json.loads` 的进程级缓存：datas.json 每个插件都要解析一次，而
// `import json` + `getattr(json, "loads")` 每次都走一遍导入机制与属性查找。
// json 模块在本进程里不会被卸载/替换，故缓存一份强引用（故意不在退出时释放，
// 仅在持有 GIL 时首次创建）。
PyObject* CachedJsonLoads() {
    static PyObject* loads = nullptr;
    if (loads) return loads;
    PyObject* json = PyImport_ImportModule("json");
    if (!json) { PyErr_Clear(); return nullptr; }
    loads = PyObject_GetAttrString(json, "loads");   // 新引用，作为缓存常驻
    Py_DECREF(json);
    if (!loads) PyErr_Clear();
    return loads;
}

PluginMeta ReadPluginMeta(const std::string& root) {
    PluginMeta meta;
    // 不再先 exists 再 fopen：ReadFileText 打不开就返回空串，语义相同且少一次 stat。
    const std::string text = ReadFileText(PathFromUtf8(root) / "datas.json");
    if (text.empty()) return meta;

    PyObject* loads = CachedJsonLoads();
    if (!loads) return meta;
    PyObject* obj = PyObject_CallFunction(loads, "s", text.c_str());
    if (!obj) { PyErr_Clear(); return meta; }
    if (!PyDict_Check(obj)) { Py_DECREF(obj); return meta; }

    PyObject* enabled = PyDict_GetItemString(obj, "enabled");     // 借用
    if (enabled) {
        const int truth = PyObject_IsTrue(enabled);
        meta.enabled = (truth != 0);
        if (truth < 0) PyErr_Clear();
    }

    PyObject* pid = PyDict_GetItemString(obj, "plugin-id");       // 借用
    if (pid) {
        const char* s = PyUnicode_AsUTF8(pid);
        if (s) meta.plugin_id = s; else PyErr_Clear();
    }

    PyObject* pres = PyDict_GetItemString(obj, "pre-plugins");    // 借用
    if (pres && PyDict_Check(pres)) {
        PyObject* key = nullptr;
        PyObject* value = nullptr;
        Py_ssize_t pos = 0;
        while (PyDict_Next(pres, &pos, &key, &value)) {
            const char* s = PyUnicode_AsUTF8(key);
            if (s) meta.pre_plugins.push_back(s); else PyErr_Clear();
        }
    }
    Py_DECREF(obj);
    return meta;
}

// `+disabled` 后缀表示禁用（ToolDelta 市场插件的禁用方式）。
bool IsDisabledItemName(const std::string& item) {
    return PluginLogic::detail::EndsWith(item, "+disabled");
}

// 按 pre-plugins 拓扑排序；依赖缺失只警告，循环依赖时保留原序追加。
std::vector<PluginEntry> SortByPrePlugins(const std::vector<PluginEntry>& entries) {
    const size_t n = entries.size();
    std::map<std::string, size_t> by_name;
    std::map<std::string, size_t> by_id;
    for (size_t i = 0; i < n; ++i) {
        by_name[entries[i].name] = i;
        if (!entries[i].meta.plugin_id.empty()) by_id[entries[i].meta.plugin_id] = i;
    }

    std::vector<std::vector<size_t> > after(n);
    std::vector<size_t> indeg(n, 0);
    for (size_t i = 0; i < n; ++i) {
        const std::vector<std::string>& pres = entries[i].meta.pre_plugins;
        for (size_t k = 0; k < pres.size(); ++k) {
            size_t dep = n;
            bool found = false;
            const std::map<std::string, size_t>::const_iterator id_it = by_id.find(pres[k]);
            if (id_it != by_id.end()) {
                dep = id_it->second;
                found = true;
            } else {
                const std::map<std::string, size_t>::const_iterator name_it = by_name.find(pres[k]);
                if (name_it != by_name.end()) {
                    dep = name_it->second;
                    found = true;
                }
            }
            if (!found) {
                LOG(LOG_WARN, "[PluginManager] pre-plugin missing: ",
                    entries[i].name, " -> ", pres[k]);
                continue;
            }
            if (dep == i) continue;
            after[dep].push_back(i);
            ++indeg[i];
        }
    }

    std::vector<PluginEntry> result;
    result.reserve(n);
    std::vector<bool> done(n, false);
    size_t emitted = 0;
    while (emitted < n) {
        size_t pick = n;
        for (size_t i = 0; i < n; ++i) {
            if (!done[i] && indeg[i] == 0) { pick = i; break; }
        }
        if (pick == n) {
            for (size_t i = 0; i < n; ++i) {
                if (!done[i]) { done[i] = true; result.push_back(entries[i]); ++emitted; }
            }
            LOG(LOG_WARN, "[PluginManager] circular plugin dependency detected");
            break;
        }
        done[pick] = true;
        result.push_back(entries[pick]);
        ++emitted;
        for (size_t k = 0; k < after[pick].size(); ++k) {
            const size_t next = after[pick][k];
            if (indeg[next] > 0) --indeg[next];
        }
    }
    return result;
}

// ---- 扫描拆成两阶段：目录遍历不碰解释器，比对才需要 ----
// 原实现把「递归遍历 + stat」整段放在 watch 线程的 PyGILState_Ensure 区间里，
// 每 1.5s 持 GIL 做一次全目录 stat —— 期间所有 Python 线程（插件回调、协议处理）
// 都被挡住。文件系统调用不涉及任何 PyObject，可以安全地放在 GIL 之外。
//
// 阶段一：纯文件系统遍历 + mtime 采样（**不需要 GIL**）。
void CollectWatchedFiles(const std::string& scripts,
                         std::vector<std::pair<std::string, long long> >& files) {
    files.clear();
    const fs::path scripts_path = PathFromUtf8(scripts);
    std::error_code ec;
    if (!fs::exists(scripts_path, ec)) return;
    fs::recursive_directory_iterator it(scripts_path, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) continue;
        if (!PluginLogic::IsWatchedFile(PathToUtf8(it->path().filename()))) continue;
        files.push_back(std::make_pair(
            PathToUtf8(it->path()), FileMtimeNanos(it->path())));
    }
}

// 阶段二：mtime 比对（**需要 GIL** —— 读 g_loadedPlugins、写 g_fileMtimes）。
// 返回带文件明细的变更表：调用方据此**只为真正改动的插件**付一次重载，
// 并把具体文件写进日志（「只重载改动的文件」的可观测落点）。
std::vector<PluginLogic::ChangedPlugin> DiffWatchedFiles(
    const std::string& scripts,
    const std::vector<std::pair<std::string, long long> >& files) {
    const std::set<std::string> loaded(g_loadedPlugins.begin(), g_loadedPlugins.end());
    return PluginLogic::DiffChangedDetailed(scripts, files, g_fileMtimes, loaded);
}

// S24：watcher 生命周期重做。
//
std::mutex              g_watchMutex;        // guards g_watchScripts / g_watchRunId / started
std::condition_variable g_watchCv;
std::string             g_watchScripts;
unsigned long long      g_watchRunId = 0;
bool                    g_watchThreadStarted = false;

// watcher 线程体：目录遍历在 GIL 之外，只有「比对 + 重载」这一段短暂持 GIL。
// 原实现在 1.5s 的每一轮都先用 PyGILState_Ensure 包住整个递归扫描，
// 扫描期间插件回调/协议线程全部被 GIL 挡住，表现为周期性微卡顿。
void WatchLoop() {
    while (true) {
        std::string scripts;
        unsigned long long runId = 0;
        {
            std::unique_lock<std::mutex> lk(g_watchMutex);
            g_watchCv.wait(lk, [] { return g_watching.load() || !Py_IsInitialized(); });
            if (!Py_IsInitialized()) return;    // 解释器终局：线程永久退出
            if (!g_watching.load()) continue;   // 只是被 StopWatch 唤醒：回到等待
            scripts = g_watchScripts;   // 本轮路径快照（之后不再读全局，避免与 StartWatch 竞争）
            runId = g_watchRunId;
        }

        // 本轮基线：只填 mtime 表、不派发变更（等价原 initialScan）。
        // 原实现把这一步放在 StartWatch 里**同步**执行 —— 而 StartWatch 属于
        // onStartGame（收包线程），于是「按开始游戏 -> 进服」要为一次全目录递归
        // stat + 一次持 GIL 的比对买单。挪到本线程后，进服路径不再承担这次遍历；
        // 基线仍在第一次变更比对（+1.5s）之前就绪，期间也不会派发任何重载，语义不变。
        {
            std::vector<std::pair<std::string, long long> > initial;
            CollectWatchedFiles(scripts, initial);
            if (!Py_IsInitialized()) return;
            GilGuard gil;
            DiffWatchedFiles(scripts, initial);
        }

        while (g_watching.load() && Py_IsInitialized()) {
            {
                std::unique_lock<std::mutex> lk(g_watchMutex);
                // 可中断的间隔等待：停止 / 换代（runId 变化）/ 解释器终局都立即返回。
                const auto interrupted = [runId] {
                    return !g_watching.load() || !Py_IsInitialized() || g_watchRunId != runId;
                };
                if (g_watchCv.wait_for(lk, std::chrono::milliseconds(kWatcherIntervalMs), interrupted))
                    break;
            }

            // 阶段一（无 GIL）：纯文件系统遍历 + mtime 采样
            std::vector<std::pair<std::string, long long> > files;
            CollectWatchedFiles(scripts, files);
            if (!Py_IsInitialized()) return;

            // 阶段二（持 GIL）：比对 mtime 表；没有变更就立刻释放，不执行任何 Python 代码
            GilGuard gil;
            const std::vector<PluginLogic::ChangedPlugin> changed =
                DiffWatchedFiles(scripts, files);
            // 只对**本轮真的变了**的插件各重载一次（DiffChangedDetailed 已按首段
            // 目录名去重，所以同一插件改 3 个文件也只 import 一次），并把改动文件
            // 逐条写进日志 —— 热重载是否真的「只动该动的」在这里可验证。
            // 每个插件 10 秒最多重载一次（裁决逻辑在 PluginLogic::PlanReloads）。
            std::vector<PluginLogic::DueReload> due;
            std::vector<std::string> deferred;
            {
                std::lock_guard<std::mutex> lk(g_reloadThrottleMutex);
                const std::set<std::string> loaded(g_loadedPlugins.begin(), g_loadedPlugins.end());
                const PluginLogic::ReloadPlan plan =
                    PluginLogic::PlanReloads(g_reloadThrottle, changed, loaded, NowMs());
                due = plan.due;
                deferred = plan.newlyDeferred;
            }

            // 「已推迟」每个插件只记一次，否则 1.5s 轮询会刷屏
            for (size_t i = 0; i < deferred.size(); ++i) {
                LOG(LOG_INFO, "[PluginManager] hot-reload deferred: ", deferred[i],
                    " (within ", PluginLogic::kReloadMinIntervalMs, "ms window)");
            }

            for (size_t i = 0; i < due.size(); ++i) {
                std::string touched;
                for (size_t f = 0; f < due[i].files.size(); ++f) {
                    if (!touched.empty()) touched += ", ";
                    touched += due[i].files[f];
                }
                LOG(LOG_INFO, "[PluginManager] hot-reload ", due[i].name,
                    " (changed files: ", touched, ")");
                const bool ok = ReloadPlugin(due[i].name);
                {
                    std::lock_guard<std::mutex> lk(g_reloadThrottleMutex);
                    PluginLogic::MarkReloadDone(g_reloadThrottle, due[i].name, NowMs());
                }
                if (!ok) {
                    LOG(LOG_WARN, "[PluginManager] hot-reload failed (will retry on next change): ",
                        due[i].name);
                }
            }
        }
    }
}

} // namespace

std::string ScriptsDir() {
    // ⚠ 与 PythonRuntime::startUp 同步给 VECTOR_PLUGIN_DIR 的口径必须一致
    //   （空 -> "./scripts"，否则 Params::plugin_dir），再取绝对路径。
    const std::string raw = Params::plugin_dir.empty() ? std::string("./scripts") : Params::plugin_dir;
    std::error_code ec;
    const fs::path abs = fs::absolute(fs::path(raw), ec);
    if (ec) return raw;
    return PathToUtf8(abs.lexically_normal());
}

const std::vector<std::string>& LoadedPlugins() { return g_loadedPlugins; }

bool IsLoaded(const std::string& name) {
    return std::find(g_loadedPlugins.begin(), g_loadedPlugins.end(), name) != g_loadedPlugins.end();
}

// 内部版本：插件根目录由调用方给出（批量加载时扫描阶段已确认它是目录），
// 省掉每个插件一次 ScriptsDir()（fs::absolute 会进内核）与一次 is_directory 判定。
static bool LoadPluginAt(const std::string& name, const std::string& plugin_root,
                         bool is_mcp, const std::string& mcp_path) {
    // 每个插件的加载耗时（含 GIL 获取 + 兼容层钩子 + import/compile）。加这条日志是为了
    // 让「进服慢」能直接归因到具体插件（本仓库铁律：先测量再优化）。
    const auto tBegin = std::chrono::steady_clock::now();
    GilGuard gil;                 // 调用方可能是网络回调线程 / main 线程（不持 GIL）
    if (name.empty()) return false;

    if (is_mcp && !mcp_path.empty()) {
        // 真身：`fop.new_mcp(mcp_path)`（把该 .mcp 的代码装载进解释器）
        CallFop("new_mcp", mcp_path);
    } else {
        std::error_code ec;
        if (fs::is_directory(PathFromUtf8(plugin_root), ec)) {
            // 兼容层：登记插件数据目录并把插件目录加入 sys.path（ToolDelta 语义）
            CallCompatPluginLoading(name, plugin_root);
            InsertSysPathFront(plugin_root);
            LoadPluginRedirect(plugin_root);
        }
    }

    // 真身：`if name in sys.modules: importlib.reload(...) else: __import__(name)`
    bool ok = false;
    PyObject* mod = BorrowModule(name.c_str());     // 借用
    if (mod) {
        PyObject* reloaded = PyImport_ReloadModule(mod);
        if (reloaded) { Py_DECREF(reloaded); ok = true; }
        else { PyErr_Print(); }
    } else {
        PyObject* imported = PyImport_ImportModule(name.c_str());
        if (imported) { Py_DECREF(imported); ok = true; }
        else { PyErr_Print(); }
    }

    const long long elapsedMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tBegin).count();
    if (ok) {
        if (!IsLoaded(name)) g_loadedPlugins.push_back(name);
        if (!is_mcp) CallCompatPluginEvent("on_plugin_loaded", name);
        LOG(LOG_INFO, "[PluginManager] plugin loaded: ", name, " (", elapsedMs, "ms)");
    } else {
        LOG(LOG_ERROR, "[PluginManager] plugin load FAILED: ", name, " (", elapsedMs, "ms)");
    }
    return ok;
}

// 把 <name> 及其**全部子模块**从 sys.modules 摘掉（含深层 a.b.c）。
//
// 为什么必须有它：importlib.reload(pkg) / PyImport_ReloadModule(pkg) 只重跑包的
// 返回实际摘掉的模块数。**调用前必须已持有 GIL**。
int PurgePluginModules(const std::string& name) {
    PyObject* modules = PyImport_GetModuleDict();      // 借用
    if (!modules) { PyErr_Clear(); return 0; }

    // 先收集再删：PyDict_Next 期间改字典是未定义行为。
    std::vector<std::string> doomed;
    const std::string prefix = name + ".";
    PyObject* key = nullptr;
    PyObject* value = nullptr;
    Py_ssize_t pos = 0;
    while (PyDict_Next(modules, &pos, &key, &value)) {
        if (!PyUnicode_Check(key)) continue;
        const char* s = PyUnicode_AsUTF8(key);
        if (!s) { PyErr_Clear(); continue; }
        if (name == s || std::strncmp(s, prefix.c_str(), prefix.size()) == 0) {
            doomed.push_back(s);
        }
    }

    int removed = 0;
    for (size_t i = 0; i < doomed.size(); ++i) {
        if (PyDict_DelItemString(modules, doomed[i].c_str()) == 0) ++removed;
        else PyErr_Clear();          // 迭代中被别人删掉：忽略
    }
    return removed;
}

bool LoadPlugin(const std::string& name, bool is_mcp, const std::string& mcp_path) {
    const std::string plugin_root = PathToUtf8(PathFromUtf8(ScriptsDir()) / PathFromUtf8(name));
    return LoadPluginAt(name, plugin_root, is_mcp, mcp_path);
}

//  热重载/卸载：按插件名精确清掉它留下的线程与监听 socket。
//  ReloadPlugin 原流程只做「注销事件 → 摘模块 → 重新 import」，旧模块建的 Python 线程
//  不在覆盖范围内：继续跑旧代码，webui 那条还握着 HTTP 端口（现象：重载后仍是旧版、
//  sendcommand 关不掉）。归属靠 target 反查模块名，故能精确到单个插件；断线强杀那套
//  「基线之外一刀切」在这里会误杀其它插件的线程，不能用。以下函数都要求已持 GIL。

// 模块名是否属于该插件：包本身，或任一子模块。
// 与 UnregisterModuleCallbacks 用同一套前缀规则（name 或 name + "."）。
static bool ModuleNameOwnedBy(const std::string& name, const std::string& prefix, const char* s) {
    if (!s || !*s) return false;
    const size_t n = strlen(s);
    if (name.size() == n && strncmp(s, name.c_str(), n) == 0) return true;
    return n > prefix.size() && strncmp(s, prefix.c_str(), prefix.size()) == 0;
}

// 读 obj.__class__.__module__ 判断归属。obj 可以是实例（绑定的 serve_forever、
// 服务对象），也可以是类本身。
static bool ClassModuleOwnedBy(PyObject* obj, const std::string& name, const std::string& prefix) {
    PyObject* cls = PyObject_GetAttrString(obj, "__class__");
    if (!cls) { PyErr_Clear(); return false; }
    PyObject* modName = PyObject_GetAttrString(cls, "__module__");
    Py_DECREF(cls);
    if (!modName) { PyErr_Clear(); return false; }
    bool ok = false;
    if (PyUnicode_Check(modName)) {
        const char* s = PyUnicode_AsUTF8(modName);
        if (s) ok = ModuleNameOwnedBy(name, prefix, s);
        else PyErr_Clear();
    }
    Py_DECREF(modName);
    return ok;
}

// 判定一个可调用对象定义在哪个模块。
//   - 绑定方法（webui 的 srv.serve_forever）-> __self__ 的类所属模块
//   - 普通函数（插件的 _worker / _watchdog）-> __module__
//   - 可调用实例（实现了 __call__ 的对象）-> 兜底看它自己的类
static bool CallableOwnedBy(PyObject* fn, const std::string& name, const std::string& prefix) {
    if (!fn || fn == Py_None) return false;

    PyObject* self = PyObject_GetAttrString(fn, "__self__");   // 只有绑定方法有
    if (self) {
        if (self != Py_None) {
            const bool ok = ClassModuleOwnedBy(self, name, prefix);
            Py_DECREF(self);
            return ok;                                          // 绑定方法只看宿主对象
        }
        Py_DECREF(self);
    } else {
        PyErr_Clear();
    }

    PyObject* modName = PyObject_GetAttrString(fn, "__module__");
    if (modName) {
        bool ok = false;
        if (PyUnicode_Check(modName)) {
            const char* s = PyUnicode_AsUTF8(modName);
            if (s) ok = ModuleNameOwnedBy(name, prefix, s);
            else PyErr_Clear();
        }
        Py_DECREF(modName);
        if (ok) return true;
    } else {
        PyErr_Clear();
    }
    return ClassModuleOwnedBy(fn, name, prefix);
}

// 线程归属：看它启动时调用的那个对象定义在哪个模块。
//
// 两处都要看，缺一个就会漏判：
//   - threading.Thread(target=...) 存在 _target
//   - threading.Timer(sec, fn) 不传 target，函数存在 function（_target 是 None）
// 插件里 Timer 用来做延迟收尾（web_shutdown 的 threading.Timer(0.6, webui.stop)），
// 漏掉它就等于「重载后 0.6 秒的延迟任务仍跑旧代码」。
static bool ThreadTargetOwnedBy(PyObject* th, const std::string& name, const std::string& prefix) {
    bool ok = false;

    PyObject* tgt = PyObject_GetAttrString(th, "_target");
    if (tgt) {
        ok = CallableOwnedBy(tgt, name, prefix);
        Py_DECREF(tgt);
    } else {
        PyErr_Clear();
    }

    if (!ok) {
        PyObject* fn = PyObject_GetAttrString(th, "function");   // threading.Timer
        if (fn) {
            ok = CallableOwnedBy(fn, name, prefix);
            Py_DECREF(fn);
        } else {
            PyErr_Clear();
        }
    }

    // 最后兜底看线程自己的类：插件自定义的 Thread 子类，target 可能全为空。
    // 标准 threading.Thread 落在 "threading"，不会误判。
    if (!ok) ok = ClassModuleOwnedBy(th, name, prefix);
    return ok;
}

// 终止该插件遗留的 Python 线程。
//
// 用 SystemExit：BaseException 子类，插件的 except Exception 吞不掉它，且只
// 终止目标线程，不像 os._exit / Py_Finalize 那样带走解释器。
//
// 投递后必须让出 GIL 并等线程真的退出再返回：目标线程要拿到 GIL 才能处理
// 这个异常，不放 GIL 死等会自锁；不等就返回则旧线程可能还在跑旧代码、还占着
// 端口 —— 那正是要修的现象。
static int StopPluginPythonThreads(const std::string& name, const char* stage) {
    if (!Py_IsInitialized()) return 0;
    const std::string prefix = name + ".";

    PyObject* thMod = PyImport_ImportModule("threading");
    if (!thMod) { PyErr_Clear(); return 0; }
    PyObject* listed = PyObject_CallMethod(thMod, "enumerate", nullptr);
    PyObject* curTh  = PyObject_CallMethod(thMod, "current_thread", nullptr);
    PyObject* mainTh = PyObject_CallMethod(thMod, "main_thread", nullptr);
    if (!curTh || !mainTh) PyErr_Clear();
    if (!listed || !PyList_Check(listed)) {
        Py_XDECREF(listed); Py_XDECREF(curTh); Py_XDECREF(mainTh);
        Py_DECREF(thMod); PyErr_Clear(); return 0;
    }

    std::vector<std::pair<long long, std::string> > victims;
    const Py_ssize_t n = PyList_Size(listed);
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject* th = PyList_GetItem(listed, i);      // 借用
        if (!th) continue;
        if (curTh && th == curTh) continue;            // 当前线程绝不投递
        if (mainTh && th == mainTh) continue;          // 主线程同理
        PyObject* identObj = PyObject_GetAttrString(th, "ident");
        if (!identObj || !PyLong_Check(identObj)) { Py_XDECREF(identObj); PyErr_Clear(); continue; }
        const long long ident = PyLong_AsLongLong(identObj);
        Py_DECREF(identObj);
        // 非 PyLong 的 "ident"（或超界整数）会留下挂着的异常，后面每一步都会莫名失败：
        // 这里直接清掉并跳过该线程，绝不把 pending 异常带出去。
        if (PyErr_Occurred()) { PyErr_Clear(); continue; }
        if (ident <= 0) continue;                      // 未 start 的线程 ident 不是正整数
        if (!ThreadTargetOwnedBy(th, name, prefix)) continue;
        std::string label = "?";
        PyObject* nm = PyObject_GetAttrString(th, "name");
        if (nm) {
            if (PyUnicode_Check(nm)) {
                const char* s = PyUnicode_AsUTF8(nm);
                if (s) label = s;
                else PyErr_Clear();
            }
            Py_DECREF(nm);
        } else {
            PyErr_Clear();
        }
        victims.push_back(std::make_pair(ident, label));
    }
    Py_XDECREF(curTh);
    Py_XDECREF(mainTh);
    Py_DECREF(listed);
    if (victims.empty()) { Py_DECREF(thMod); return 0; }

    int killed = 0;
    for (size_t i = 0; i < victims.size(); i++) {
        // Python 3.12: int PyThreadState_SetAsyncExc(unsigned long id, PyObject* exc)
        // 返回受影响线程数（0 = 线程已退出；1 = 已投递）。
        const int r = PyThreadState_SetAsyncExc(
            static_cast<unsigned long>(victims[i].first), PyExc_SystemExit);
        if (r > 0) {
            killed += r;
            LOG(LOG_INFO, "[PluginManager] stop-plugin [", stage, "]: SystemExit -> ", name,
                " / ", victims[i].second, " (ident ", victims[i].first, ")");
        }
    }
    if (killed <= 0) { Py_DECREF(thMod); return 0; }

    // 存活复查：以 threading._active 为真相源（ident 会复用，只看 ident 不可信）。
    auto aliveCount = [&]() -> int {
        PyObject* act = PyObject_CallMethod(thMod, "_active", nullptr);
        if (!act || !PyDict_Check(act)) { Py_XDECREF(act); PyErr_Clear(); return -1; }
        int alive = 0;
        for (size_t i = 0; i < victims.size(); i++) {
            PyObject* key = PyLong_FromLongLong(victims[i].first);
            if (!key) { PyErr_Clear(); continue; }
            const int has = PyDict_Contains(act, key);
            Py_DECREF(key);
            if (has == 1) alive++;
        }
        Py_DECREF(act);
        return alive;
    };
    auto sleepNoGil = [](int ms) {
        Py_BEGIN_ALLOW_THREADS
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        Py_END_ALLOW_THREADS
    };

    int alive = aliveCount();
    for (int round = 0; round < 30 && alive > 0; round++) {   // 30 x 50ms = 1.5s
        sleepNoGil(50);
        alive = aliveCount();
    }
    if (alive > 0) {
        // 第二轮：覆盖「刚被唤醒、还没走到字节码边界」的那些。
        for (size_t i = 0; i < victims.size(); i++) {
            PyThreadState_SetAsyncExc(
                static_cast<unsigned long>(victims[i].first), PyExc_SystemExit);
        }
        for (int round = 0; round < 10 && alive > 0; round++) {   // 再 0.5s
            sleepNoGil(50);
            alive = aliveCount();
        }
    }
    Py_DECREF(thMod);
    if (alive > 0) {
        LOG(LOG_WARN, "[PluginManager] stop-plugin [", stage, "]: ", name, " 仍有 ", alive,
            " 个线程未退出（可能卡在不可中断的 C 调用里）");
    }
    return killed;
}

// 关掉该插件遗留的 socketserver 监听 socket。
//
// serve_forever 的 finally 只清 __shutdown_request 并置 __is_shut_down，不关
// socket；服务实例又待在「模块 <-> 类 <-> 实例」的循环引用里，引用计数回收不到
// 它，端口就一直被占着 —— 新实例 bind 失败后只能漂到下一个端口，用户看到的是
// 「网页还是旧的 / 端口变了」。这里按「实例的类属于该插件」精确挑出来关。
static int ClosePluginServers(const std::string& name, const char* stage) {
    if (!Py_IsInitialized()) return 0;
    const std::string prefix = name + ".";

    PyObject* ssMod = PyImport_ImportModule("socketserver");
    PyObject* gcMod = PyImport_ImportModule("gc");
    if (!ssMod || !gcMod) { Py_XDECREF(ssMod); Py_XDECREF(gcMod); PyErr_Clear(); return 0; }
    PyObject* base = PyObject_GetAttrString(ssMod, "BaseServer");
    PyObject* objs = PyObject_CallMethod(gcMod, "get_objects", nullptr);
    Py_DECREF(ssMod);
    Py_DECREF(gcMod);
    if (!base || !objs || !PyList_Check(objs)) {
        Py_XDECREF(base); Py_XDECREF(objs); PyErr_Clear(); return 0;
    }

    int closed = 0;
    const Py_ssize_t n = PyList_Size(objs);
    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject* obj = PyList_GetItem(objs, i);       // 借用
        if (!obj) continue;
        const int isSrv = PyObject_IsInstance(obj, base);
        if (isSrv != 1) { if (isSrv < 0) PyErr_Clear(); continue; }
        if (!ClassModuleOwnedBy(obj, name, prefix)) continue;
        PyObject* r = PyObject_CallMethod(obj, "server_close", nullptr);
        if (r) { Py_DECREF(r); closed++; }
        else { PyErr_Clear(); }
    }
    Py_DECREF(base);
    Py_DECREF(objs);
    if (closed > 0) {
        LOG(LOG_INFO, "[PluginManager] stop-plugin [", stage, "]: ", name,
            " 关闭 ", closed, " 个监听 socket");
    }
    return closed;
}

// 卸载/重载前的统一收尾：先停线程，再关监听 socket。
// 顺序不能反 —— 线程还活着时关 socket，serve_forever 会在 select 上报错。
static void StopPluginLeftovers(const std::string& name, const char* stage) {
    StopPluginPythonThreads(name, stage);
    ClosePluginServers(name, stage);
}

bool UnloadPlugin(const std::string& name) {
    GilGuard gil;
    CallCompatPluginEvent("on_plugin_unloaded", name);
    CallPluginUninit(name);

    // 真身：遍历 engine.get_events_info() 按 `cb.__module__ == name` 精准注销。
    const int removed = UnregisterModuleCallbacks(name);
    // 卸载同样要停线程：否则插件被卸掉了，它的线程还在跑旧代码。
    StopPluginLeftovers(name, "unload");

    for (std::vector<std::string>::iterator it = g_loadedPlugins.begin();
         it != g_loadedPlugins.end(); ++it) {
        if (*it == name) { g_loadedPlugins.erase(it); break; }
    }

    // 连同子模块一起摘干净（旧版本只删包本身，子模块留着 → 见 PurgePluginModules 注释）。
    const int purged = PurgePluginModules(name);
    LOG(LOG_INFO, "[PluginManager] plugin unloaded: ", name,
        " (events removed: ", removed, ", modules purged: ", purged, ")");
    return true;
}

//  断线停机：先通知，3 秒后强制终止残留插件线程
// 线程基线：LoadAllPlugins 之前记录一次，ForceStop 只对「基线之外」的线程动手，
// 因此不会误杀主线程、宿主线程、Python 运行时自身的线程。
// 存 Python 侧 thread.ident（long long）。用 ident 而不是 std::thread::id：
// 插件线程全部由 Python 的 threading 创建，宿主拿不到它们的 std::thread 对象。
static std::set<long long> g_threadBaseline;
static std::mutex          g_threadBaselineMtx;
static std::atomic<bool>   g_stopScheduled{ false };

namespace {

// 读 Python threading.enumerate() 里所有线程的 ident。调用方须已持 GIL。
// 失败返回空 vector（视为「读不到」而非「一个线程都没有」）。
std::vector<long long> CurrentPythonThreadIdents() {
    std::vector<long long> out;
    PyObject* mod = PyImport_ImportModule("threading");
    if (!mod) { PyErr_Clear(); return out; }
    PyObject* en = PyObject_CallMethod(mod, "enumerate", nullptr);
    Py_DECREF(mod);
    if (!en) { PyErr_Clear(); return out; }
    if (PyList_Check(en)) {
        const Py_ssize_t n = PyList_Size(en);
        for (Py_ssize_t i = 0; i < n; i++) {
            PyObject* th = PyList_GetItem(en, i);      // 借用引用
            if (!th) continue;
            PyObject* ident = PyObject_GetAttrString(th, "ident");
            if (ident && PyLong_Check(ident)) out.push_back(PyLong_AsLongLong(ident));
            Py_XDECREF(ident);
        }
    }
    Py_DECREF(en);
    return out;
}

} // namespace

void SnapshotPluginThreadBaseline() {
    GilGuard gil;
    const std::vector<long long> ids = CurrentPythonThreadIdents();
    std::lock_guard<std::mutex> lk(g_threadBaselineMtx);
    g_threadBaseline.clear();
    for (long long v : ids) g_threadBaseline.insert(v);
    LOG(LOG_INFO, "[PluginManager] thread baseline: ", g_threadBaseline.size(), " threads");
}

// 强制终止：对「基线之外、仍然活着」的 Python 线程逐个投递 SystemExit。
//
// 为什么用 SystemExit：它是 BaseException 的子类，插件的 `except Exception`
// 吞不掉它；而它只终止目标线程，不会像 os._exit / Py_Finalize 那样带走解释器。
// 唯一代价是插件可能来不及做 finally 清理 —— 但走到这一步说明它已经无视了
// 一次礼貌通知，残留的破坏（对着已断连接空转 / 重连时灌指令）比清理更要紧。
//
// 打两轮：第一轮投递后，卡在阻塞调用的线程要等它返回 Python 才会看到异常，
// 第二轮覆盖「刚被唤醒、还没跑到异常检查点」的那些。中间隔 1 秒。
static int ForceStopPluginThreadsOnce(const char* stage) {
    if (!Py_IsInitialized()) return 0;
    GilGuard gil;
    const std::vector<long long> now = CurrentPythonThreadIdents();
    if (now.empty()) return 0;

    std::set<long long> baseline;
    {
        std::lock_guard<std::mutex> lk(g_threadBaselineMtx);
        baseline = g_threadBaseline;
    }

    // 取 SystemExit 类型（内建，无需 import）。
    PyObject* exc = PyExc_SystemExit;
    if (!exc) return 0;

    // 这里用 asyncio 的口径：**不**直接调 PyThreadState_SetAsyncExc 之前先确认
    // 线程还活着；宁可少杀也不能对已退出的 id 下手（那个 id 可能已被复用）。
    PyObject* mod = PyImport_ImportModule("threading");
    if (!mod) { PyErr_Clear(); return 0; }
    PyObject* byIdObj = PyObject_CallMethod(mod, "_active", nullptr);
    Py_DECREF(mod);
    if (!byIdObj || !PyDict_Check(byIdObj)) { Py_XDECREF(byIdObj); PyErr_Clear(); return 0; }

    int killed = 0;
    for (long long ident : now) {
        if (baseline.count(ident)) continue;          // 基线内的线程不动
        PyObject* key = PyLong_FromLongLong(ident);
        PyObject* th  = key ? PyDict_GetItem(byIdObj, key) : nullptr;   // 借用
        Py_XDECREF(key);
        if (!th) continue;                             // 已退出：跳过，id 不再可信
        // 主线程/当前线程绝不投递。
        PyObject* isDaemon = PyObject_GetAttrString(th, "daemon");
        const bool daemon = (isDaemon == Py_True);
        Py_XDECREF(isDaemon);
        // Python 3.12: int PyThreadState_SetAsyncExc(unsigned long id, PyObject* exc)
        // 返回受影响线程数（0 = 线程已退出；1 = 已投递）。
        const int n = PyThreadState_SetAsyncExc(
            static_cast<unsigned long>(ident), exc);
        if (n > 0) {
            killed += n;
            LOG(LOG_WARN, "[PluginManager] force-stop [", stage, "]: SystemExit -> thread ",
                ident, (daemon ? " (daemon)" : ""));
        }
    }
    Py_DECREF(byIdObj);
    return killed;
}

void NotifyAndForceStopPlugins(const std::string& reason) {
    // ① 先通知 —— **每次**都发，不做去重。
    //    断线可能被两条路径触发（Disconnect(5) 与传输层丢失），而插件可能只在其中
    //    一个时机上才准备好收停；少发一次就少一次自觉退出的机会。
    //    重复触发 ModEventUnInit 本身是安全的：插件的收停动作都该是幂等的
    //    （set 事件、cancel job），多发一次不会造成额外副作用。
    {
        PythonEventEngine engine;
        engine.trigger("ModEventUnInit");
    }
    LOG(LOG_INFO, "[PluginManager] plugin stop notified (", reason,
        "), force-stop in 3000ms if threads remain");

    // ② 强制阶段只允许一个在跑（两个强杀线程同时动手会互相抢线程、刷重复日志）。
    if (g_stopScheduled.exchange(true, std::memory_order_acq_rel)) return;

    std::thread([reason] {
        std::this_thread::sleep_for(std::chrono::milliseconds(3000));

        // ② 3 秒后：还有插件线程活着就强制终止。
        const int k1 = ForceStopPluginThreadsOnce("3s");
        if (k1 > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            const int k2 = ForceStopPluginThreadsOnce("4s");
            LOG(LOG_WARN, "[PluginManager] plugin force-stop done: ", k1, " + ", k2,
                " thread(s) terminated (", reason, ")");
        } else {
            LOG(LOG_INFO, "[PluginManager] all plugin threads exited within 3s, "
                "no force-stop needed (", reason, ")");
        }
        g_stopScheduled.store(false, std::memory_order_release);
    }).detach();
}

bool LoadAllPlugins() {
    GilGuard gil;                 // ← 闪退根因入口：onStartGame 尾部由此进入 CPython
    // 记下「加载插件之前」的线程集合。ForceStop 只对之后新增的线程动手，
    // 因此不会误杀主线程 / 宿主线程 / Python 运行时线程。
    // 必须在 import 任何插件**之前**记，否则插件模块顶层起的线程会被算进基线。
    SnapshotPluginThreadBaseline();
    // 总耗时：这条链路整体跑在收包线程（onStartGame）上，直接计入「按开始游戏 -> 进服」
    // 的延迟，因此必须可观测（每个插件的分项耗时见 LoadPluginAt）。
    const auto tBegin = std::chrono::steady_clock::now();
    const std::string scripts = ScriptsDir();
    const fs::path scripts_path = PathFromUtf8(scripts);
    std::error_code ec;
    if (!fs::exists(scripts_path, ec)) {
        LOG(LOG_WARN, "[PluginManager] scripts/ not found, skipping: ", scripts);
        return false;
    }

    const bool use_mcp = ConfigLoader::use_mcp;   // 真身 `engine.get_mcp_load_config()`

    // 真身 `sorted(os.listdir(SCRIPTS_DIR))`
    std::vector<std::string> items;
    {
        fs::directory_iterator it(scripts_path, ec);
        const fs::directory_iterator end;
        for (; !ec && it != end; it.increment(ec)) {
            items.push_back(PathToUtf8(it->path().filename()));
        }
    }
    PluginLogic::SortNames(items);

    int attempted = 0;   // 实际尝试加载的插件数（含失败项），供总耗时日志使用
    if (use_mcp) {
        for (size_t i = 0; i < items.size(); ++i) {
            if (!PluginLogic::IsMcpEntry(items[i])) continue;
            const std::string path = PathToUtf8(scripts_path / PathFromUtf8(items[i]));
            ++attempted;
            LoadPluginAt(PluginLogic::StripMcpSuffix(items[i]), std::string(), true, path);
        }
    } else {
        // 同时支持两种目录布局：
        //   * Vector 旧布局：<item>/<item>/__init__.py
        //   * ToolDelta 市场布局：<item>/__init__.py
        // 并读取 datas.json 的 enabled / plugin-id / pre-plugins。
        std::vector<PluginEntry> entries;
        for (size_t i = 0; i < items.size(); ++i) {
            std::error_code dec;
            const fs::path item_path = scripts_path / PathFromUtf8(items[i]);
            if (!fs::is_directory(item_path, dec) || dec) continue;
            if (IsDisabledItemName(items[i])) {
                LOG(LOG_INFO, "[PluginManager] plugin disabled (+disabled): ", items[i]);
                continue;
            }

            PluginEntry entry;
            entry.name = items[i];
            entry.root = PathToUtf8(item_path);

            std::error_code mec;
            if (fs::exists(item_path / "__init__.py", mec) && !mec) {
                entry.market_layout = true;
            } else {
                const fs::path inner = item_path / PathFromUtf8(items[i]) / "__init__.py";
                std::error_code iec;
                if (!fs::exists(inner, iec) || iec) continue;
            }

            entry.meta = ReadPluginMeta(entry.root);
            if (!entry.meta.enabled) {
                LOG(LOG_INFO, "[PluginManager] plugin disabled (datas.json): ", items[i]);
                continue;
            }
            entries.push_back(entry);
        }

        const std::vector<PluginEntry> ordered = SortByPrePlugins(entries);
        attempted = (int)ordered.size();
        for (size_t i = 0; i < ordered.size(); ++i) {
            LoadPluginAt(ordered[i].name, ordered[i].root, false, std::string());
        }
    }
    const long long elapsedMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tBegin).count();
    LOG(LOG_INFO, "[PluginManager] load all: ", attempted, " plugins, ", elapsedMs, "ms");
    return true;
}

bool ReloadPlugin(const std::string& name) {
    GilGuard gil;
    if (!IsLoaded(name)) {
        LOG(LOG_WARN, "[PluginManager] plugin not loaded: ", name);
        return false;
    }

    CallCompatPluginEvent("on_plugin_unloaded", name);
    CallPluginUninit(name);
    UnregisterModuleCallbacks(name);

    // 旧模块创建的线程（webui 的 serve_forever、worker、看门狗）不会因为
    // 摘模块而消失，它们继续跑旧代码；这里按插件名精确停掉再重导。
    StopPluginLeftovers(name, "reload");

    if (ConfigLoader::use_mcp) {
        const std::string mcp_path = PathToUtf8(
            PathFromUtf8(ScriptsDir()) / PathFromUtf8(name + ".mcp"));
        std::error_code ec;
        if (fs::exists(PathFromUtf8(mcp_path), ec)) CallFop("reload_mcp", mcp_path);
    }

    // 先把整张模块图（包 + 所有子模块）从 sys.modules 摘掉，再做一次**全新 import**。
    //
    // 旧实现是 PyImport_ReloadModule(BorrowModule(name))：只重跑 __init__.py，而
    // __init__.py 里 `from . import compat, webui, placer` 命中的是 sys.modules 中
    // 残留的旧子模块对象 —— 改了 submodule 源码，重载后跑的仍是旧代码。用户视角
    // 就是「改了 webui.py 页面没变、非得重启进程」。
    //
    // 这里 purge + ImportModule 的组合才等价于「改动文件 = 重新加载整个插件」。
    // （ReloadModule 对已被摘除的模块无从下手，所以只在 purge 失败时回落到它。）
    const int purged = PurgePluginModules(name);

    // 重导前重放加载前的环境准备（与 LoadPluginAt 同一套）：把插件根目录/libs
    // 压回 sys.path 顶端、重置「当前插件」上下文。purge 只清模块，不清这些；
    // 少了这一步，插件在 reload 后 import 自己的子包可能命中别的插件目录。
    const std::string plugin_root = PathToUtf8(PathFromUtf8(ScriptsDir()) / PathFromUtf8(name));
    {
        std::error_code dec;
        if (fs::is_directory(PathFromUtf8(plugin_root), dec)) {
            CallCompatPluginLoading(name, plugin_root);
            InsertSysPathFront(plugin_root);
            LoadPluginRedirect(plugin_root);
        }
    }

    PyObject* fresh = nullptr;
    if (purged > 0) {
        fresh = PyImport_ImportModule(name.c_str());   // 新引用
    } else {
        PyObject* mod = BorrowModule(name.c_str());    // 借用
        if (!mod) {
            LOG(LOG_ERROR, "[PluginManager] plugin module missing, cannot reload: ", name);
            return false;
        }
        fresh = PyImport_ReloadModule(mod);            // 新引用
    }

    if (fresh) {
        Py_DECREF(fresh);
        CallCompatPluginEvent("on_plugin_loaded", name);
        LOG(LOG_INFO, "[PluginManager] plugin reloaded: ", name,
            " (modules purged: ", purged, ")");
        return true;
    }
    LOG(LOG_ERROR, "[PluginManager] plugin reload FAILED: ", name,
        " (modules purged: ", purged, ")");
    PyErr_Print();
    return false;
}

bool ReloadAllPlugins() {
    GilGuard gil;                 // HostMain `--do_main reload` 从 main 线程进入
    LOG(LOG_INFO, "[PluginManager] reloading all plugins...");

    {
        PythonEventEngine engine;
        engine.trigger("ModEventUnInit");
    }
    // 兼容层：清空事件注册表与插件实例表，重载后由 plugin_entry 重新登记
    CallCompatResetAll();
    CallEngineNoArg("cleanup_user");
    CallEngineNoArg("clear_all_user_protocol_event");
    // 真身这里还会 `engine.register(_do_mcp_compile, "mcp_compile")` 把打包入口
    // 重新挂回用户事件表。本工程已由 C++ 打包器（Core/McpPacker + --do_main
    // mcp_compile）接管该入口，无需再向 Python 注册，故此处**有意跳过**。

    const bool use_mcp = ConfigLoader::use_mcp;
    const std::vector<std::string> snapshot = g_loadedPlugins;   // 真身 `list(_loaded_plugins)`
    for (size_t i = 0; i < snapshot.size(); ++i) {
        const std::string& name = snapshot[i];
        if (use_mcp) {
            const std::string mcp_path = PathToUtf8(
                PathFromUtf8(ScriptsDir()) / PathFromUtf8(name + ".mcp"));
            std::error_code ec;
            if (fs::exists(PathFromUtf8(mcp_path), ec)) CallFop("reload_mcp", mcp_path);
        }
        // ModEventUnInit 只是礼貌通知，不保证线程退出；逐个按名停，避免旧线程
        // 与新 import 出来的模块并存（也避免误杀其它插件的线程）。
        StopPluginLeftovers(name, "reload-all");
        PyObject* mod = BorrowModule(name.c_str());
        if (mod) {
            PyObject* r = PyImport_ReloadModule(mod);
            if (r) { Py_DECREF(r); LOG(LOG_INFO, "[PluginManager] plugin reloaded: ", name); }
            else { LOG(LOG_ERROR, "[PluginManager] plugin reload FAILED: ", name); PyErr_Print(); }
        } else {
            PyObject* r = PyImport_ImportModule(name.c_str());
            if (r) { Py_DECREF(r); LOG(LOG_INFO, "[PluginManager] plugin reloaded (import): ", name); }
            else { LOG(LOG_ERROR, "[PluginManager] plugin reload FAILED: ", name); PyErr_Clear(); }
        }
    }

    {
        PythonEventEngine engine;
        engine.trigger("ModEventStartUp");
    }
    LOG(LOG_INFO, "[PluginManager] reload complete (", g_loadedPlugins.size(), " plugins)");
    return true;
}

bool LoadAllPluginsAsync(std::function<void()> onLoaded) {
    static std::atomic<bool> loading(false);
    if (loading.exchange(true, std::memory_order_acq_rel)) return false;
    const auto tBegin = std::chrono::steady_clock::now();
    std::thread([onLoaded, tBegin]() {
        LoadAllPlugins();
        StartWatch();
        if (onLoaded) onLoaded();
        const long long elapsedMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tBegin).count();
        LOG(LOG_INFO, "[PluginManager] async load finished: ",
            g_loadedPlugins.size(), " plugins (", elapsedMs, "ms)");
        loading.store(false, std::memory_order_release);
    }).detach();
    LOG(LOG_INFO, "[PluginManager] async plugin loading started (non-blocking)");
    return true;
}

void StartWatch() {
    // 真身 `if _watching: return`（幂等）
    bool expected = false;
    if (!g_watching.compare_exchange_strong(expected, true)) return;

    {
        std::lock_guard<std::mutex> lk(g_watchMutex);
        g_watchScripts = ScriptsDir();
        ++g_watchRunId;   // 让上一轮（若还有残留）立即作废
        if (!g_watchThreadStarted) {
            // 常驻线程只创建一次；见 WatchLoop 上方关于 detach 的说明。
            std::thread t(&WatchLoop);
            t.detach();
            g_watchThreadStarted = true;
        }
    }
    g_watchCv.notify_all();
    LOG(LOG_INFO, "[PluginManager] file watcher started");
}

void StopWatch() {
    if (!g_watching.exchange(false)) return;
    g_watchCv.notify_all();   // 立刻唤醒睡眠中的 watcher，不必等满 1.5s 间隔
    LOG(LOG_INFO, "[PluginManager] file watcher stopped");
}

bool IsWatching() { return g_watching.load(); }

} // namespace PluginManager
