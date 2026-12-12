#include "Network/TanApi.h"
#include "Core/PathUtf8.h"          // PathToUtf8：与插件加载共用同一份转码

#include <Python.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxQueuedEvents = 512;         // 插件卡住时最多积压的包事件
constexpr size_t kMaxQueuedCmds = 4096;          // 待发包/转服指令上限
constexpr size_t kMaxPayload = 64 * 1024;        // 单包载荷上限

TanApi* g_owner = nullptr;                       // 单进程单房主，Python 回调靠它回到宿主
PyObject* g_api_module = nullptr;                // tan_api 模块（常驻，故意不释放）

struct GilLock {
    PyGILState_STATE state;
    GilLock() : state(PyGILState_Ensure()) {}
    ~GilLock() { PyGILState_Release(state); }
};

// PathToUtf8 原本在本文件与 Core/PluginManager.cpp 各有一份**逐行等价**实现。
// 收敛到 Core/PathUtf8.h（header-only），本文件只引入别名。
using pathutf8::PathToUtf8;
void LogPyError(const std::string& what) {
    PyObject* type = nullptr;
    PyObject* value = nullptr;
    PyObject* tb = nullptr;
    PyErr_Fetch(&type, &value, &tb);
    PyErr_NormalizeException(&type, &value, &tb);
    std::string text = what;
    if (value) {
        PyObject* s = PyObject_Str(value);
        if (s) {
            const char* utf8 = PyUnicode_AsUTF8(s);
            if (utf8) {
                text += "：";
                text += utf8;
            }
            Py_DECREF(s);
        }
    }
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(tb);
    if (g_owner) g_owner->LogMessage(text);
}

void AppendSysPath(const std::string& path) {
    PyObject* sys = PyImport_ImportModule("sys");
    if (!sys) {
        PyErr_Clear();
        return;
    }
    PyObject* list = PyObject_GetAttrString(sys, "path");
    PyObject* item = PyUnicode_FromString(path.c_str());
    if (list && item) PyList_Append(list, item);
    Py_XDECREF(item);
    Py_XDECREF(list);
    Py_DECREF(sys);
}

// 找到部署自带的 Python（exe 同目录或当前目录下的 python312/）。
std::string FindPythonHome() {
    std::vector<fs::path> candidates;
    candidates.push_back(fs::path("python312"));
    candidates.push_back(fs::current_path() / "python312");
#ifdef _WIN32
    wchar_t exe[MAX_PATH] = { 0 };
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
        candidates.push_back(fs::path(exe).parent_path() / "python312");
    }
#endif
    for (const fs::path& dir : candidates) {
        if (fs::exists(dir / "Lib")) return fs::absolute(dir).string();
    }
    return std::string();
}

bool EnsurePython() {
    if (Py_IsInitialized()) return true;

    PyConfig config;
    PyConfig_InitPythonConfig(&config);
    config.site_import = 0;            // 与 PythonRuntime 一致：不读用户 site
    config.user_site_directory = 0;
    config.use_environment = 0;        // 不受宿主 PYTHONHOME/PYTHONPATH 干扰

    const std::string home = FindPythonHome();

    PyStatus status = PyStatus_Ok();
    if (!home.empty()) {
        status = PyConfig_SetBytesString(&config, &config.home, home.c_str());
    }
    if (!PyStatus_Exception(status)) {
        status = Py_InitializeFromConfig(&config);
    }
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status)) {
        if (g_owner) g_owner->LogMessage("内嵌 Python 初始化失败，插件未加载");
        return false;
    }

    // 主线程让出 GIL，后续各线程统一用 PyGILState_Ensure 取。
    PyEval_SaveThread();

    if (!home.empty()) {
        GilLock gil;
        const std::string site = home + "\\Lib\\site-packages";
        if (fs::exists(site)) AppendSysPath(site);
    }
    return true;
}

bool PayloadFromObject(PyObject* obj, std::vector<uint8_t>& out) {
    out.clear();
    if (!obj || obj == Py_None) return true;
    if (PyBytes_Check(obj)) {
        const Py_ssize_t n = PyBytes_GET_SIZE(obj);
        const char* p = PyBytes_AS_STRING(obj);
        out.assign((const uint8_t*)p, (const uint8_t*)p + n);
        return true;
    }
    if (PyByteArray_Check(obj)) {
        const Py_ssize_t n = PyByteArray_GET_SIZE(obj);
        const char* p = PyByteArray_AS_STRING(obj);
        out.assign((const uint8_t*)p, (const uint8_t*)p + n);
        return true;
    }
    if (PyUnicode_Check(obj)) {
        Py_ssize_t n = 0;
        const char* p = PyUnicode_AsUTF8AndSize(obj, &n);
        if (!p) {
            PyErr_Clear();
            return false;
        }
        out.assign((const uint8_t*)p, (const uint8_t*)p + n);
        return true;
    }
    return false;
}

// ---------------- tan_api 模块（插件脚本用） ----------------

// send_packet / broadcast_packet 的共用实现。
//
// 两个函数原杬是 20 行逐字重复（包 ID 范围检查、PayloadFromObject、
// 错误串、PyLong_FromLong(rc)），差异只有两处：
//   · ParseTuple 格式串与是否解析 nid；
//   · QueueSend 的目标（nid vs "*" 广播）。
// 并后 broadcast 叒是把 nid 固定为 "*"。
static PyObject* SendPacketImpl(PyObject* args, bool broadcast) {
    const char* nid = broadcast ? "*" : nullptr;
    unsigned int packet_id = 0;
    PyObject* payload_obj = nullptr;
    const char* fmt = broadcast ? "I|O:broadcast_packet" : "sI|O:send_packet";
    if (broadcast) {
        if (!PyArg_ParseTuple(args, fmt, &packet_id, &payload_obj)) return nullptr;
    } else {
        if (!PyArg_ParseTuple(args, fmt, &nid, &packet_id, &payload_obj)) return nullptr;
    }
    if (packet_id > 0xFFFF) {
        PyErr_SetString(PyExc_ValueError, "packet_id 超出范围");
        return nullptr;
    }
    std::vector<uint8_t> payload;
    if (!PayloadFromObject(payload_obj, payload)) {
        PyErr_SetString(PyExc_TypeError, "payload 必须是 bytes / bytearray / str");
        return nullptr;
    }
    const int rc = g_owner ? g_owner->QueueSend(nid, (uint16_t)packet_id,
                                                payload.empty() ? nullptr : payload.data(),
                                                payload.size())
                           : -1;
    return PyLong_FromLong(rc);
}

PyObject* PySendPacket(PyObject*, PyObject* args) { return SendPacketImpl(args, false); }
PyObject* PyBroadcastPacket(PyObject*, PyObject* args) { return SendPacketImpl(args, true); }

PyObject* PyWatchPacket(PyObject*, PyObject* args) {
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(args); ++i) {
        const long id = PyLong_AsLong(PyTuple_GET_ITEM(args, i));
        if (PyErr_Occurred()) return nullptr;
        if (id < 0 || id > 0xFFFF) {
            PyErr_SetString(PyExc_ValueError, "packet_id 超出范围");
            return nullptr;
        }
        if (g_owner) g_owner->AddWatch((uint16_t)id);
    }
    Py_RETURN_NONE;
}

PyObject* PyTransferPlayer(PyObject*, PyObject* args) {
    const char* nid = nullptr;
    const char* host = nullptr;
    int port = 0;
    if (!PyArg_ParseTuple(args, "ssi:transfer_player", &nid, &host, &port)) {
        return nullptr;
    }
    const int rc = g_owner ? g_owner->QueueTransfer(nid, host ? host : "", port) : -1;
    return PyLong_FromLong(rc);
}

PyObject* PyKickPlayer(PyObject*, PyObject* args) {
    const char* nid = nullptr;
    if (!PyArg_ParseTuple(args, "s:kick_player", &nid)) return nullptr;
    const int rc = g_owner ? g_owner->QueueKick(nid) : -1;
    return PyLong_FromLong(rc);
}

PyObject* PyOnlineGuests(PyObject*, PyObject*) {
    const std::vector<TanApi::Guest> guests = g_owner ? g_owner->SnapshotGuests()
                                                      : std::vector<TanApi::Guest>();
    PyObject* list = PyList_New((Py_ssize_t)guests.size());
    if (!list) return nullptr;
    for (size_t i = 0; i < guests.size(); ++i) {
        PyObject* item = Py_BuildValue("(sI)", guests[i].nid.c_str(),
                                       (unsigned)guests[i].player_id);
        if (!item) {
            Py_DECREF(list);
            return nullptr;
        }
        PyList_SET_ITEM(list, (Py_ssize_t)i, item);
    }
    return list;
}

PyObject* PySendText(PyObject*, PyObject* args) {
    const char* message = nullptr;
    const char* nid = "*";
    if (!PyArg_ParseTuple(args, "s|s:send_text", &message, &nid)) return nullptr;
    const int rc = g_owner ? g_owner->QueueText(nid, message) : -1;
    return PyLong_FromLong(rc);
}

PyObject* PyBroadcastText(PyObject*, PyObject* args) {
    const char* message = nullptr;
    if (!PyArg_ParseTuple(args, "s:broadcast_text", &message)) return nullptr;
    const int rc = g_owner ? g_owner->QueueText("*", message) : -1;
    return PyLong_FromLong(rc);
}

PyObject* PyGetGuest(PyObject*, PyObject* args) {
    const char* nid = nullptr;
    if (!PyArg_ParseTuple(args, "s:get_guest", &nid)) return nullptr;
    const std::vector<TanApi::Guest> guests = g_owner ? g_owner->SnapshotGuests()
                                                      : std::vector<TanApi::Guest>();
    for (const TanApi::Guest& g : guests) {
        if (g.nid == nid) {
            return Py_BuildValue("{s:s,s:I}", "nid", g.nid.c_str(),
                                 "player_id", (unsigned)g.player_id);
        }
    }
    Py_RETURN_NONE;
}

PyObject* PyGetRoomInfo(PyObject*, PyObject*) {
    TanApi::RoomInfo info;
    if (g_owner) info = g_owner->SnapshotRoom();
    return Py_BuildValue("{s:I,s:s,s:s}",
                         "room_id", (unsigned)info.room_id,
                         "host_nid", info.host_nid.c_str(),
                         "game_version", info.game_version.c_str());
}

PyObject* PyLog(PyObject*, PyObject* args) {
    const char* message = nullptr;
    if (!PyArg_ParseTuple(args, "s:log", &message)) return nullptr;
    if (g_owner) g_owner->LogMessage(message ? message : "");
    Py_RETURN_NONE;
}

PyObject* PyRegister(PyObject*, PyObject* args) {
    PyObject* callback = nullptr;
    const char* event = nullptr;
    if (!PyArg_ParseTuple(args, "Os:register", &callback, &event)) return nullptr;
    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError, "callback 必须是可调用对象");
        return nullptr;
    }
    if (g_owner) g_owner->RegisterEvent(event ? event : "", callback);
    Py_RETURN_NONE;
}

PyObject* PyUnregister(PyObject*, PyObject* args) {
    PyObject* callback = nullptr;
    const char* event = nullptr;
    if (!PyArg_ParseTuple(args, "Os:unregister", &callback, &event)) return nullptr;
    const bool removed = g_owner ? g_owner->UnregisterEvent(event ? event : "", callback)
                                 : false;
    return PyBool_FromLong(removed ? 1 : 0);
}

PyObject* PyIsRegistered(PyObject*, PyObject* args) {
    PyObject* callback = nullptr;
    const char* event = nullptr;
    if (!PyArg_ParseTuple(args, "Os:is_registered", &callback, &event)) return nullptr;
    const bool found = g_owner ? g_owner->IsEventRegistered(event ? event : "", callback)
                               : false;
    return PyBool_FromLong(found ? 1 : 0);
}

PyObject* PyTrigger(PyObject*, PyObject* args) {
    const char* event = nullptr;
    if (!PyArg_ParseTuple(args, "s:trigger", &event)) return nullptr;
    PyObject* extra = PyTuple_GetSlice(args, 1, PyTuple_GET_SIZE(args));
    if (!extra) return nullptr;
    if (g_owner) g_owner->TriggerEvent(event ? event : "", extra);
    Py_DECREF(extra);
    Py_RETURN_NONE;
}

PyMethodDef kApiMethods[] = {
    { "send_packet", (PyCFunction)PySendPacket, METH_VARARGS,
      "send_packet(nid, packet_id, payload=b'')" },
    { "broadcast_packet", (PyCFunction)PyBroadcastPacket, METH_VARARGS,
      "broadcast_packet(packet_id, payload=b'')" },
    { "watch_packet", (PyCFunction)PyWatchPacket, METH_VARARGS,
      "watch_packet(*packet_ids)" },
    { "transfer_player", (PyCFunction)PyTransferPlayer, METH_VARARGS,
      "transfer_player(nid, host, port)" },
    { "kick_player", (PyCFunction)PyKickPlayer, METH_VARARGS, "kick_player(nid)" },
    { "send_text", (PyCFunction)PySendText, METH_VARARGS, "send_text(message, nid='*')" },
    { "broadcast_text", (PyCFunction)PyBroadcastText, METH_VARARGS, "broadcast_text(message)" },
    { "online_guests", (PyCFunction)PyOnlineGuests, METH_NOARGS,
      "online_guests() -> [(nid, player_id)]" },
    { "get_players", (PyCFunction)PyOnlineGuests, METH_NOARGS,
      "get_players() -> [(nid, player_id)]" },
    { "get_guest", (PyCFunction)PyGetGuest, METH_VARARGS,
      "get_guest(nid) -> {'nid':..., 'player_id':...} | None" },
    { "get_room_info", (PyCFunction)PyGetRoomInfo, METH_NOARGS,
      "get_room_info() -> {'room_id':..., 'host_nid':..., 'game_version':...}" },
    { "log", (PyCFunction)PyLog, METH_VARARGS, "log(message)" },
    { "register", (PyCFunction)PyRegister, METH_VARARGS,
      "register(callback, event)" },
    { "unregister", (PyCFunction)PyUnregister, METH_VARARGS,
      "unregister(callback, event) -> bool" },
    { "is_registered", (PyCFunction)PyIsRegistered, METH_VARARGS,
      "is_registered(callback, event) -> bool" },
    { "trigger", (PyCFunction)PyTrigger, METH_VARARGS,
      "trigger(event, *args)" },
    { nullptr, nullptr, 0, nullptr }
};

bool EnsureApiModule() {
    if (g_api_module) return true;
    static PyModuleDef def = {
        PyModuleDef_HEAD_INIT, "tan_api",
        "本地联机转服插件 API（TanApi 注入）", -1, kApiMethods
    };
    PyObject* mod = PyModule_Create(&def);
    if (!mod) {
        LogPyError("创建 tan_api 模块失败");
        return false;
    }
    if (PyDict_SetItemString(PyImport_GetModuleDict(), "tan_api", mod) < 0) {
        LogPyError("注册 tan_api 模块失败");
        Py_DECREF(mod);
        return false;
    }
    g_api_module = mod;   // 常驻强引用（sys.modules 也持有一份）
    return true;
}

// engine 风格事件名归一：忽略大小写与下划线，兼容短名。
std::string NormalizeEvent(const char* name) {
    std::string key;
    for (const char* p = name ? name : ""; *p; ++p) {
        const char c = (char)std::tolower((unsigned char)*p);
        if (c == '_' || c == ' ' || c == '-') continue;
        key.push_back(c);
    }
    if (key == "modeventstartup" || key == "modeventstart" ||
        key == "roomstart" || key == "startup") {
        return "room_start";
    }
    if (key == "modeventuninit" || key == "modeventunload" ||
        key == "roomstop" || key == "shutdown") {
        return "room_stop";
    }
    if (key == "onguestjoin" || key == "guestjoin" || key == "playerjoin") {
        return "guest_join";
    }
    if (key == "onguestleave" || key == "guestleave" || key == "playerleave") {
        return "guest_leave";
    }
    if (key == "onpacket" || key == "packet") return "packet";
    if (key == "ontextpacket" || key == "text" || key == "chat") return "text";
    if (key == "ontick" || key == "tick") return "tick";
    return std::string(name ? name : "");
}

void InjectApi(PyObject* globals) {
    PyDict_SetItemString(globals, "tan_api", g_api_module);
    PyObject* dict = PyModule_GetDict(g_api_module);
    if (!dict) return;
    PyObject* key = nullptr;
    PyObject* value = nullptr;
    Py_ssize_t pos = 0;
    while (PyDict_Next(dict, &pos, &key, &value)) {
        const char* name = PyUnicode_AsUTF8(key);
        if (!name || name[0] == '_') continue;
        PyDict_SetItem(globals, key, value);
    }
}

void* FetchCallable(PyObject* globals, const char* name) {
    PyObject* fn = PyDict_GetItemString(globals, name);
    if (fn && PyCallable_Check(fn)) {
        Py_INCREF(fn);
        return fn;
    }
    return nullptr;
}

void CallNoResult(PyObject* fn, PyObject* args, const std::string& what) {
    if (!fn) return;
    PyObject* result = PyObject_CallObject(fn, args);
    if (!result) {
        LogPyError(what);
    }
    else {
        Py_DECREF(result);
    }
}

} // namespace

TanApi::TanApi() { g_owner = this; }

TanApi::~TanApi() {
    Unload();
    if (g_owner == this) g_owner = nullptr;
}

void TanApi::Bind(SendFn send, TransferFn transfer, KickFn kick,
                  GuestsFn guests, TextFn text, RoomInfoFn room, LogFn log) {
    m_send = std::move(send);
    m_transfer = std::move(transfer);
    m_kick = std::move(kick);
    m_guests = std::move(guests);
    m_text = std::move(text);
    m_room = std::move(room);
    m_log = std::move(log);
}

size_t TanApi::LoadPlugins(const std::string& dir) {
    Unload();
    g_owner = this;

    if (!EnsurePython()) {
        LogMessage("插件未加载：内嵌 Python 初始化失败");
        return 0;
    }

    GilLock gil;
    if (!EnsureApiModule()) {
        LogMessage("插件未加载：tan_api 模块创建失败");
        return 0;
    }
    // 插件目录加入 sys.path：同目录的 _helper.py 可以直接 import。
    {
        std::error_code abs_ec;
        const fs::path abs_dir = fs::absolute(fs::path(dir), abs_ec);
        if (!abs_ec) AppendSysPath(abs_dir.string());
    }

    // 插件来源：支持三种形态
    //   plugins/<name>.py                     单文件插件
    //   plugins/<name>/__init__.py            目录插件
    //   plugins/<name>/<name>/__init__.py     与租赁服 scripts/ 相同的双层同名结构
    struct PluginSource {
        fs::path entry;       // 实际执行的 .py
        fs::path import_dir;  // 加入 sys.path 的目录（同目录模块可直接 import）
        std::string name;
    };
    std::error_code ec;
    std::vector<PluginSource> sources;
    fs::directory_iterator it(dir, ec);
    fs::directory_iterator end;
    if (ec) {
        LogMessage("插件目录不存在或无法读取：" + dir);
        return 0;
    }
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        const fs::path entry = it->path();
        const std::string base = PathToUtf8(entry.filename());
        if (base.empty() || base[0] == '_' || base[0] == '.') continue;
        if (fs::is_directory(entry, ec)) {
            if (base == "__pycache__") continue;
            const fs::path double_init = entry / base / "__init__.py";
            if (fs::exists(double_init, ec)) {
                sources.push_back({ double_init, entry / base, base });
                continue;
            }
            const fs::path init = entry / "__init__.py";
            if (fs::exists(init, ec)) {
                sources.push_back({ init, entry, base });
            }
            continue;
        }
        if (entry.extension() != ".py") continue;
        const std::string stem = PathToUtf8(entry.stem());
        if (stem.empty() || stem[0] == '_' || stem[0] == '.') continue;
        sources.push_back({ entry, fs::path(dir), stem });
    }
    std::sort(sources.begin(), sources.end(),
              [](const PluginSource& a, const PluginSource& b) {
                  return PathToUtf8(a.entry.filename()) < PathToUtf8(b.entry.filename());
              });

    for (const PluginSource& src : sources) {
        const std::string stem = src.name;
        std::error_code abs_ec;
        const fs::path abs_import = fs::absolute(src.import_dir, abs_ec);
        if (!abs_ec) AppendSysPath(abs_import.string());
        const std::string entry_path = PathToUtf8(src.entry);
        std::ifstream in(src.entry, std::ios::binary);
        if (!in) {
            LogMessage("插件读取失败：" + entry_path);
            continue;
        }
        std::string source((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());

        PyObject* globals = PyDict_New();
        if (!globals) {
            PyErr_Clear();
            continue;
        }
        const std::string module_name = "tan_plugin_" + stem;
        PyObject* name_obj = PyUnicode_FromString(module_name.c_str());
        if (name_obj) {
            PyDict_SetItemString(globals, "__name__", name_obj);
            Py_DECREF(name_obj);
        }
        PyObject* file_obj = PyUnicode_FromString(entry_path.c_str());
        if (file_obj) {
            PyDict_SetItemString(globals, "__file__", file_obj);
            Py_DECREF(file_obj);
        }
        InjectApi(globals);

        PyObject* code = Py_CompileString(source.c_str(), entry_path.c_str(), Py_file_input);
        if (!code) {
            LogPyError("插件编译失败：" + stem);
            Py_DECREF(globals);
            continue;
        }
        PyObject* result = PyEval_EvalCode(code, globals, globals);
        Py_DECREF(code);
        if (!result) {
            LogPyError("插件执行失败：" + stem);
            Py_DECREF(globals);
            continue;
        }
        Py_DECREF(result);

        PyObject* enabled = PyDict_GetItemString(globals, "ENABLED");
        if (enabled) {
            const int on = PyObject_IsTrue(enabled);
            if (on < 0) PyErr_Clear();
            if (on == 0) {
                Py_DECREF(globals);
                continue;
            }
        }

        // PACKET_LISTENERS = [...] 等价于在插件里调 watch_packet(...)
        PyObject* listeners = PyDict_GetItemString(globals, "PACKET_LISTENERS");
        if (listeners && PySequence_Check(listeners)) {
            const Py_ssize_t count = PySequence_Size(listeners);
            if (count < 0) PyErr_Clear();
            for (Py_ssize_t i = 0; i < count; ++i) {
                PyObject* item = PySequence_GetItem(listeners, i);
                if (!item) {
                    PyErr_Clear();
                    continue;
                }
                const long id = PyLong_AsLong(item);
                Py_DECREF(item);
                if (PyErr_Occurred()) {
                    PyErr_Clear();
                    continue;
                }
                if (id >= 0 && id <= 0xFFFF) AddWatch((uint16_t)id);
            }
        }

        PyPlugin plugin;
        plugin.name = stem;
        PyObject* display = PyDict_GetItemString(globals, "PLUGIN_NAME");
        if (display && PyUnicode_Check(display)) {
            const char* utf8 = PyUnicode_AsUTF8(display);
            if (utf8) plugin.name = utf8;
        }
        plugin.globals = globals;
        plugin.resolve = FetchCallable(globals, "resolve_transfer_target");
        plugin.on_room_start = FetchCallable(globals, "on_room_start");
        plugin.on_room_stop = FetchCallable(globals, "on_room_stop");
        plugin.on_guest_join = FetchCallable(globals, "on_guest_join");
        plugin.on_guest_leave = FetchCallable(globals, "on_guest_leave");
        plugin.on_packet = FetchCallable(globals, "on_packet");
        plugin.on_text = FetchCallable(globals, "on_text");
        plugin.on_tick = FetchCallable(globals, "on_tick");

        m_plugins.push_back(plugin);
        LogMessage("已加载转服插件：" + plugin.name);
    }
    m_last_tick = std::chrono::steady_clock::now();
    return m_plugins.size();
}

void TanApi::Unload() {
    if (Py_IsInitialized()) {
        GilLock gil;
        for (EventHandler& h : m_handlers) {
            Py_XDECREF((PyObject*)h.callback);
        }
        for (PyPlugin& p : m_plugins) {
            Py_XDECREF((PyObject*)p.on_tick);
            Py_XDECREF((PyObject*)p.on_text);
            Py_XDECREF((PyObject*)p.on_packet);
            Py_XDECREF((PyObject*)p.on_guest_leave);
            Py_XDECREF((PyObject*)p.on_guest_join);
            Py_XDECREF((PyObject*)p.on_room_stop);
            Py_XDECREF((PyObject*)p.on_room_start);
            Py_XDECREF((PyObject*)p.resolve);
            Py_XDECREF((PyObject*)p.globals);
        }
    }
    m_plugins.clear();
    m_handlers.clear();

    std::lock_guard<std::mutex> lk(m_mutex);
    m_watched.clear();
    m_events.clear();
    m_texts.clear();
    m_sends.clear();
    m_moves.clear();
    m_text_cmds.clear();
    m_targets.clear();
    m_seen_guests.clear();
    m_watch_active.store(false, std::memory_order_release);
}

void TanApi::OnRoomStart(uint32_t room_id, const std::string& host_nid) {
    if (m_plugins.empty() || !Py_IsInitialized()) return;
    GilLock gil;
    PyObject* args = Py_BuildValue("(Is)", (unsigned)room_id, host_nid.c_str());
    if (!args) {
        PyErr_Clear();
        return;
    }
    for (PyPlugin& p : m_plugins) {
        CallNoResult((PyObject*)p.on_room_start, args,
                     p.name + " on_room_start 异常");
    }
    DispatchEvent("room_start", args);
    Py_DECREF(args);
}

void TanApi::OnRoomStop() {
    if (m_plugins.empty() || !Py_IsInitialized()) return;
    GilLock gil;
    for (PyPlugin& p : m_plugins) {
        CallNoResult((PyObject*)p.on_room_stop, nullptr,
                     p.name + " on_room_stop 异常");
    }
    DispatchEvent("room_stop", nullptr);
}

void TanApi::OnPacket(const std::string& nid, uint32_t player_id, uint32_t packet_id,
                      const uint8_t* payload, size_t size) {
    if (!m_watch_active.load(std::memory_order_acquire)) return;
    if (packet_id > 0xFFFF) return;
    const uint16_t pid = (uint16_t)packet_id;

    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_watched.find(pid) == m_watched.end()) return;
    if (m_events.size() >= kMaxQueuedEvents) return;
    PacketEvent ev;
    ev.nid = nid;
    ev.player_id = player_id;
    ev.packet_id = pid;
    const size_t n = (std::min)(size, kMaxPayload);
    if (n && payload) ev.payload.assign(payload, payload + n);
    m_events.push_back(std::move(ev));
}

void TanApi::OnText(const std::string& nid, uint32_t player_id,
                    const std::string& source_name, const std::string& message) {
    if (m_plugins.empty()) return;
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_texts.size() >= kMaxQueuedEvents) return;
    TextEvent ev;
    ev.nid = nid;
    ev.player_id = player_id;
    ev.source_name = source_name;
    ev.message = message;
    m_texts.push_back(std::move(ev));
}

bool TanApi::CachedTarget(const std::string& nid, std::string* host, int* port) const {
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_targets.find(nid);
    if (it == m_targets.end()) return false;
    if (host) *host = it->second.first;
    if (port) *port = it->second.second;
    return true;
}

void TanApi::Poll() {
    if (m_plugins.empty() || !Py_IsInitialized()) return;

    std::vector<Guest> guests = SnapshotGuests();

    std::vector<Guest> joined;
    std::vector<std::pair<std::string, uint32_t>> left;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        std::map<std::string, uint32_t> current;
        for (const Guest& g : guests) current[g.nid] = g.player_id;
        for (const auto& kv : current) {
            if (m_seen_guests.find(kv.first) == m_seen_guests.end()) {
                joined.push_back({ kv.first, kv.second });
            }
        }
        for (const auto& kv : m_seen_guests) {
            if (current.find(kv.first) == current.end()) left.push_back(kv);
        }
        m_seen_guests.swap(current);
    }

    std::deque<PacketEvent> events;
    std::deque<TextEvent> texts;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        events.swap(m_events);
        texts.swap(m_texts);
    }

    {
        GilLock gil;
        for (const Guest& g : joined) {
            PyObject* args = Py_BuildValue("(sI)", g.nid.c_str(), (unsigned)g.player_id);
            if (!args) {
                PyErr_Clear();
                continue;
            }
            for (PyPlugin& p : m_plugins) {
                CallNoResult((PyObject*)p.on_guest_join, args,
                             p.name + " on_guest_join 异常");
            }
            DispatchEvent("guest_join", args);
            Py_DECREF(args);
        }
        for (const auto& kv : left) {
            PyObject* args = Py_BuildValue("(sI)", kv.first.c_str(), (unsigned)kv.second);
            if (!args) {
                PyErr_Clear();
                continue;
            }
            for (PyPlugin& p : m_plugins) {
                CallNoResult((PyObject*)p.on_guest_leave, args,
                             p.name + " on_guest_leave 异常");
            }
            DispatchEvent("guest_leave", args);
            Py_DECREF(args);
        }

        RefreshTargets(guests);

        for (const PacketEvent& ev : events) {
            PyObject* payload = PyBytes_FromStringAndSize(
                ev.payload.empty() ? "" : (const char*)ev.payload.data(),
                (Py_ssize_t)ev.payload.size());
            if (!payload) {
                PyErr_Clear();
                continue;
            }
            PyObject* args = Py_BuildValue("(sIIO)", ev.nid.c_str(),
                                           (unsigned)ev.player_id,
                                           (unsigned)ev.packet_id, payload);
            Py_DECREF(payload);
            if (!args) {
                PyErr_Clear();
                continue;
            }
            for (PyPlugin& p : m_plugins) {
                CallNoResult((PyObject*)p.on_packet, args,
                             p.name + " on_packet 异常");
            }
            DispatchEvent("packet", args);
            Py_DECREF(args);
        }

        // 客户端聊天：on_text(nid, player_id, source_name, message)
        for (const TextEvent& ev : texts) {
            PyObject* args = Py_BuildValue("(sIss)", ev.nid.c_str(),
                                           (unsigned)ev.player_id,
                                           ev.source_name.c_str(), ev.message.c_str());
            if (!args) {
                PyErr_Clear();
                continue;
            }
            for (PyPlugin& p : m_plugins) {
                CallNoResult((PyObject*)p.on_text, args, p.name + " on_text 异常");
            }
            DispatchEvent("text", args);
            Py_DECREF(args);
        }

        // 周期钩子：on_tick(elapsed_seconds)
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - m_last_tick).count();
        m_last_tick = now;
        PyObject* tick_args = Py_BuildValue("(d)", elapsed);
        if (tick_args) {
            for (PyPlugin& p : m_plugins) {
                CallNoResult((PyObject*)p.on_tick, tick_args, p.name + " on_tick 异常");
            }
            DispatchEvent("tick", tick_args);
            Py_DECREF(tick_args);
        }
        else {
            PyErr_Clear();
        }
    }

    FlushCommands();
}

void TanApi::RefreshTargets(const std::vector<Guest>& guests) {
    std::map<std::string, std::pair<std::string, int>> targets;
    for (const Guest& g : guests) {
        for (PyPlugin& p : m_plugins) {
            PyObject* fn = (PyObject*)p.resolve;
            if (!fn) continue;
            PyObject* result = PyObject_CallFunction(fn, "sI", g.nid.c_str(),
                                                     (unsigned)g.player_id);
            if (!result) {
                LogPyError("resolve_transfer_target 异常");
                continue;
            }
            if (result != Py_None && PySequence_Check(result)) {
                PyObject* host = PySequence_GetItem(result, 0);
                PyObject* port = PySequence_GetItem(result, 1);
                std::string h;
                long port_num = 0;
                if (host && PyUnicode_Check(host)) {
                    const char* utf8 = PyUnicode_AsUTF8(host);
                    if (utf8) h = utf8;
                }
                if (port && PyLong_Check(port)) port_num = PyLong_AsLong(port);
                if (!h.empty() && port_num > 0 && port_num <= 65535) {
                    targets[g.nid] = std::make_pair(h, (int)port_num);
                    Py_XDECREF(host);
                    Py_XDECREF(port);
                    Py_DECREF(result);
                    break;
                }
                Py_XDECREF(host);
                Py_XDECREF(port);
            }
            Py_DECREF(result);
        }
    }
    std::lock_guard<std::mutex> lk(m_mutex);
    m_targets.swap(targets);
}

void TanApi::FlushCommands() {
    std::deque<SendCmd> sends;
    std::deque<MoveCmd> moves;
    std::deque<TextCmd> texts;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        sends.swap(m_sends);
        moves.swap(m_moves);
        texts.swap(m_text_cmds);
    }
    for (const SendCmd& cmd : sends) {
        if (m_send) m_send(cmd.nid, cmd.packet_id, cmd.payload);
    }
    for (const TextCmd& cmd : texts) {
        if (m_text) m_text(cmd.nid, cmd.message);
    }
    for (const MoveCmd& cmd : moves) {
        if (cmd.kick) {
            if (m_kick) m_kick(cmd.nid);
        }
        else if (m_transfer) {
            m_transfer(cmd.nid, cmd.host, cmd.port);
        }
    }
}

int TanApi::QueueSend(const std::string& nid, uint16_t packet_id,
                      const void* payload, size_t size) {
    if (size && !payload) return -1;
    if (size > kMaxPayload) return -1;
    std::vector<uint8_t> data;
    if (size) data.assign((const uint8_t*)payload, (const uint8_t*)payload + size);
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_sends.size() >= kMaxQueuedCmds) return -1;
    SendCmd cmd;
    cmd.nid = nid.empty() ? "*" : nid;
    cmd.packet_id = packet_id;
    cmd.payload = std::move(data);
    m_sends.push_back(std::move(cmd));
    return 1;
}

int TanApi::QueueTransfer(const std::string& nid, const std::string& host, int port) {
    if (nid.empty()) return -1;
    MoveCmd cmd;
    cmd.kick = false;
    cmd.nid = nid;
    cmd.host = host;
    cmd.port = port;
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_moves.size() >= kMaxQueuedCmds) return -1;
    m_moves.push_back(std::move(cmd));
    return 1;
}

int TanApi::QueueKick(const std::string& nid) {
    if (nid.empty()) return -1;
    MoveCmd cmd;
    cmd.kick = true;
    cmd.nid = nid;
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_moves.size() >= kMaxQueuedCmds) return -1;
    m_moves.push_back(std::move(cmd));
    return 1;
}

int TanApi::QueueText(const std::string& nid, const std::string& message) {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_text_cmds.size() >= kMaxQueuedCmds) return -1;
    TextCmd cmd;
    cmd.nid = nid.empty() ? "*" : nid;
    cmd.message = message;
    m_text_cmds.push_back(std::move(cmd));
    return 1;
}

void TanApi::AddWatch(uint16_t packet_id) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_watched.insert(packet_id);
    }
    m_watch_active.store(true, std::memory_order_release);
}

std::vector<TanApi::Guest> TanApi::SnapshotGuests() {
    if (!m_guests) return std::vector<Guest>();
    return m_guests();
}

TanApi::RoomInfo TanApi::SnapshotRoom() {
    if (!m_room) return RoomInfo();
    return m_room();
}

void TanApi::LogMessage(const std::string& message) {
    if (m_log) m_log(message);
}

// ---------------- 事件注册（engine.register 风格） ----------------

void TanApi::RegisterEvent(const std::string& event, void* callback) {
    if (!callback) return;
    const std::string name = NormalizeEvent(event.c_str());
    for (const EventHandler& h : m_handlers) {
        if (h.event == name && h.callback == callback) return;   // 重复注册去重
    }
    Py_INCREF((PyObject*)callback);
    EventHandler handler;
    handler.event = name;
    handler.callback = callback;
    m_handlers.push_back(handler);
}

bool TanApi::UnregisterEvent(const std::string& event, void* callback) {
    const std::string name = NormalizeEvent(event.c_str());
    for (auto it = m_handlers.begin(); it != m_handlers.end(); ++it) {
        if (it->event == name && it->callback == callback) {
            Py_DECREF((PyObject*)it->callback);
            m_handlers.erase(it);
            return true;
        }
    }
    return false;
}

bool TanApi::IsEventRegistered(const std::string& event, void* callback) const {
    const std::string name = NormalizeEvent(event.c_str());
    for (const EventHandler& h : m_handlers) {
        if (h.event == name && h.callback == callback) return true;
    }
    return false;
}

void TanApi::TriggerEvent(const std::string& event, void* args) {
    DispatchEvent(NormalizeEvent(event.c_str()), args);
}

void TanApi::DispatchEvent(const std::string& event, void* args) {
    // 先快照并各自 INCREF：处理器可能在回调里 unregister。
    std::vector<void*> callbacks;
    for (const EventHandler& h : m_handlers) {
        if (h.event != event) continue;
        Py_INCREF((PyObject*)h.callback);
        callbacks.push_back(h.callback);
    }
    if (callbacks.empty()) return;
    for (void* callback : callbacks) {
        PyObject* result = PyObject_CallObject((PyObject*)callback, (PyObject*)args);
        if (!result) {
            LogPyError("事件 " + event + " 处理器异常");
        }
        else {
            Py_DECREF(result);
        }
        Py_DECREF((PyObject*)callback);
    }
}
