// py_neolib.cpp - Python C extension wrapping NeoLib C API (module name: neolib).
// Uses the Python 3 PyBytes_* API (no PyString_*).
//   import neolib; neolib.get_all_online_players(); neolib.send_game_packet(pid, json_str)

#include <Python.h>
#include "NeoLib.h"
#include "SubChunkClient.h"   // try_get_block_hash：只查本地子区块缓存，不产生网络往返
#include "engine_wrapper.h"
#include "Logger.h"
#include <string>
#include <cstring>
#include <cstdlib>   // free() —— 配对 NeoLib.cpp 的 strdup_alloc()
#include <vector>    // try_get_block_hash_batch / block_hash_by_name_and_states
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

// Helper: NeoLib char* -> Python 对象（新引用，调用方负责 DECREF）
// 所有权契约：NeoLib 导出的 char* 多数由 strdup_alloc() 产出（本进程 malloc + memcpy），
static PyObject* obj_from_char(const char* s) {
    if (!s) {
        Py_RETURN_NONE;
    }
    PyObject* result = PyBytes_FromString(s);
    free(const_cast<char*>(s));
    return result;
}

//  Helper: extract C string from Python bytes or str
//  出错返回 nullptr 并设置异常；out_len（可选）返回真实字节长度（不含结尾 0）
static const char* py_to_cstr(PyObject* obj, const char** out_owned, Py_ssize_t* out_len = nullptr) {
    *out_owned = nullptr;
    if (out_len) *out_len = 0;
    // Py_None 必须显式报错并设置异常。否则返回 nullptr 时无异常，
    // CPython 会把它转成 "SystemError: returned NULL without setting an error"，
    // 掩盖真正的调用错误（传了 None 而不是 bytes/str）。
    if (obj == Py_None) {
        PyErr_SetString(PyExc_TypeError, "expected bytes or str, got None");
        return nullptr;
    }
    if (PyBytes_Check(obj)) {
        Py_ssize_t len = 0;
        char* buf = nullptr;
        int rc = PyBytes_AsStringAndSize(obj, &buf, &len);
        if (rc != 0) { PyErr_SetString(PyExc_TypeError, "bytes argument invalid"); return nullptr; }
        // Must null-terminate; PyString_AsString does not guarantee null termination
        // For safety, allocate and copy
        char* copy = (char*)malloc((size_t)len + 1);
        if (!copy) { PyErr_NoMemory(); return nullptr; }
        memcpy(copy, buf, (size_t)len);
        copy[len] = '\0';
        if (out_len) *out_len = len;
        *out_owned = copy;
        return copy;
    }
    if (PyUnicode_Check(obj)) {
        PyObject* bytes = PyUnicode_AsUTF8String(obj);
        if (!bytes) return nullptr;
        Py_ssize_t len = 0;
        char* buf = nullptr;
        int rc = PyBytes_AsStringAndSize(bytes, &buf, &len);
        if (rc != 0) { Py_DECREF(bytes); return nullptr; }
        char* copy = (char*)malloc((size_t)len + 1);
        if (!copy) { Py_DECREF(bytes); PyErr_NoMemory(); return nullptr; }
        memcpy(copy, buf, (size_t)len);
        copy[len] = '\0';
        Py_DECREF(bytes);
        if (out_len) *out_len = len;
        *out_owned = copy;
        return copy;
    }
    PyErr_SetString(PyExc_TypeError, "expected bytes or str");
    return nullptr;
}

static void free_owned_str(const char* s, const char* owned) {
    (void)s;
    if (owned) free((void*)owned);
}

// ── 异步作业句柄 ─────────────────────────────────────────────────────
struct JobState {
    std::atomic<bool> done{ false };
    std::string result;          // 工作线程最后一次写，done 之后才读
};

static std::mutex g_jobMutex;
static std::map<std::string, std::shared_ptr<JobState>> g_jobs;
static std::atomic<unsigned long long> g_jobSeq{ 0 };
static constexpr size_t kMaxPendingJobs = 256;

// 起一个工作线程执行 fn，返回 token（失败返回空串）。
static std::string job_submit(std::function<std::string()> fn) {
    std::shared_ptr<JobState> st;
    std::string token;
    {
        std::lock_guard<std::mutex> lk(g_jobMutex);
        // 有界：插件漏取结果时不会让表无限长。满则拒绝，调用方回落到同步路径。
        if (g_jobs.size() >= kMaxPendingJobs) return std::string();
        token = "j" + std::to_string(++g_jobSeq);
        st = std::make_shared<JobState>();
        g_jobs[token] = st;
    }
    try {
        std::thread([st, fn]() {
            std::string r;
            try {
                r = fn();
            } catch (...) {
                r.clear();
            }
            st->result = std::move(r);
            st->done.store(true, std::memory_order_release);
        }).detach();
    } catch (...) {
        std::lock_guard<std::mutex> lk(g_jobMutex);
        g_jobs.erase(token);
        return std::string();
    }
    return token;
}

// 非阻塞取结果。返回 (done, result)。
//   done=false —— 还在跑，result 为 None
//   done=true  —— 已结束，result 是 json 字符串（可能是空串）或 None（未知 token）
static PyObject* job_poll_impl(const std::string& token) {
    std::shared_ptr<JobState> st;
    {
        std::lock_guard<std::mutex> lk(g_jobMutex);
        auto it = g_jobs.find(token);
        if (it == g_jobs.end()) {
            // 未知 token（已取走过 / 从未存在）：按「已完成且无结果」返回，
            // 让调用方不必区分「还没提交」与「已经取走」。
            PyObject* t = Py_BuildValue("(OO)", Py_True, Py_None);
            return t;
        }
        st = it->second;
    }
    if (!st->done.load(std::memory_order_acquire)) {
        return Py_BuildValue("(OO)", Py_False, Py_None);
    }
    std::string out;
    {
        std::lock_guard<std::mutex> lk(g_jobMutex);
        g_jobs.erase(token);
    }
    out = std::move(st->result);
    PyObject* payload = PyBytes_FromStringAndSize(out.data(), (Py_ssize_t)out.size());
    if (!payload) return nullptr;
    PyObject* t = Py_BuildValue("(ON)", Py_True, payload);   // N 窃取引用
    return t;
}

static PyObject* py_job_poll(PyObject* self, PyObject* args) {
    (void)self;
    const char* token = nullptr;
    Py_ssize_t len = 0;
    if (!PyArg_ParseTuple(args, "s#", &token, &len)) return nullptr;
    return job_poll_impl(std::string(token, (size_t)len));
}

// job_pending() -> int —— 在飞作业数（排障用）。
static PyObject* py_job_pending(PyObject* self) {
    (void)self;
    std::lock_guard<std::mutex> lk(g_jobMutex);
    return PyLong_FromSize_t(g_jobs.size());
}

// send_websocket_command_need_response(cmd, retriever_id)
// 它们都要正确处理 py_to_cstr 的 owned 串：第二个参数失败时必须先释放第一个，
typedef void (*SendCmd1Fn)(char*);
typedef void (*SendCmd2Fn)(char*, char*);

static PyObject* py_send_cmd_impl1(PyObject* args, SendCmd1Fn fn) {
    PyObject* cmd_obj;
    if (!PyArg_ParseTuple(args, "O", &cmd_obj)) return nullptr;
    const char* cmd_owned = nullptr;
    const char* cmd = py_to_cstr(cmd_obj, &cmd_owned);
    if (!cmd) return nullptr;
    fn((char*)cmd);
    free_owned_str(cmd, cmd_owned);
    Py_RETURN_NONE;
}

static PyObject* py_send_cmd_impl2(PyObject* args, SendCmd2Fn fn) {
    PyObject* cmd_obj;
    PyObject* rid_obj;
    if (!PyArg_ParseTuple(args, "OO", &cmd_obj, &rid_obj)) return nullptr;
    const char* cmd_owned = nullptr;
    const char* rid_owned = nullptr;
    const char* cmd = py_to_cstr(cmd_obj, &cmd_owned);
    if (!cmd) return nullptr;
    const char* rid = py_to_cstr(rid_obj, &rid_owned);
    if (!rid) { free_owned_str(cmd, cmd_owned); return nullptr; }   // 必须先释放 cmd
    fn((char*)cmd, (char*)rid);
    free_owned_str(cmd, cmd_owned);
    free_owned_str(rid, rid_owned);
    Py_RETURN_NONE;
}

// send_websocket_command_need_response(cmd, retriever_id)
static PyObject* py_send_ws_cmd_need_resp(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_cmd_impl2(args, &SendWebSocketCommandNeedResponse);
}

// send_player_command_need_response(cmd, retriever_id)
static PyObject* py_send_player_cmd_need_resp(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_cmd_impl2(args, &SendPlayerCommandNeedResponse);
}

// send_websocket_command_omit_response(cmd)
static PyObject* py_send_ws_cmd_omit_resp(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_cmd_impl1(args, &SendWebSocketCommandOmitResponse);
}

// send_player_command_omit_response(cmd)
static PyObject* py_send_player_cmd_omit_resp(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_cmd_impl1(args, &SendPlayerCommandOmitResponse);
}

// send_wo_command(cmd)
static PyObject* py_send_wo_command(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_cmd_impl1(args, &SendWOCommand);
}

//  send_game_packet(packet_id, json_str) -> err_str|None
static PyObject* py_send_game_packet(PyObject* self, PyObject* args) {
    (void)self;
    int32_t packet_id;
    const char* json_str = nullptr;
    const char* json_owned = nullptr;
    PyObject* json_obj;

    if (!PyArg_ParseTuple(args, "iO", &packet_id, &json_obj)) return nullptr;
    json_str = py_to_cstr(json_obj, &json_owned);
    if (!json_str) return nullptr;

    char* r = nullptr;
    // 发游戏包要走序列化 + 连接队列，可能被背压挡住；持 GIL 发会把解释器一起卡住。
    Py_BEGIN_ALLOW_THREADS
    r = SendGamePacket((GoInt)packet_id, (char*)json_str);
    Py_END_ALLOW_THREADS
    free_owned_str(json_str, json_owned);
    return obj_from_char(r);
}

// send_*_game_packet 四个入口的共用实现
// 否则含中文的数据会被截断（这个 bug 历史上真实出现过）。四份副本
typedef char* (*SendGamePacketFn)(int32_t, const char*, int32_t);

static PyObject* py_send_game_packet_impl(PyObject* args, SendGamePacketFn fn) {
    int32_t packet_id;
    PyObject* data_obj;
    if (!PyArg_ParseTuple(args, "iO", &packet_id, &data_obj)) return nullptr;

    const char* data = nullptr;
    const char* owned = nullptr;
    Py_ssize_t len = 0;
    data = py_to_cstr(data_obj, &owned, &len);
    if (!data) return nullptr;   // py_to_cstr 已设置 PyErr，无 owned 可释放

    // 用 py_to_cstr 回填的真实字节长度，避免 str 输入被按字符数截断。
    // 发送同样可能被背压挡住，GIL 先放掉。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = fn(packet_id, data, (int32_t)len);
    Py_END_ALLOW_THREADS
    free_owned_str(data, owned);
    return obj_from_char(r);
}

static PyObject* py_send_json_game_packet(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_game_packet_impl(args, &SendJsonGamePacket);
}

static PyObject* py_send_msgpack_game_packet(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_game_packet_impl(args, &SendMsgpackGamePacket);
}

static PyObject* py_send_custom_game_packet(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_game_packet_impl(args, &SendCustomGamePacket);
}

static PyObject* py_send_bytes_game_packet(PyObject* self, PyObject* args) {
    (void)self;
    return py_send_game_packet_impl(args, &SendBytesGamePacket);
}

//  listen_all_packets()
static PyObject* py_listen_all_packets(PyObject* self) {
    (void)self;
    ListenAllPackets();
    Py_RETURN_NONE;
}

//  reset_listen_packets_status()
static PyObject* py_reset_listen_packets_status(PyObject* self) {
    (void)self;
    ResetListenPacketsStatus();
    Py_RETURN_NONE;
}

//  get_packet_name_id_mapping() -> str|None
static PyObject* py_get_packet_name_id_mapping(PyObject* self) {
    (void)self;
    char* r = GetPacketNameIDMapping();
    return obj_from_char(r);
}

//  get_client_maintained_bot_basic_info() -> str|None
static PyObject* py_get_client_bot_basic_info(PyObject* self) {
    (void)self;
    char* r = GetClientMaintainedBotBasicInfo();
    return obj_from_char(r);
}

//  get_client_maintained_extend_info() -> str|None
static PyObject* py_get_client_extend_info(PyObject* self) {
    (void)self;
    char* r = GetClientMaintainedExtendInfo();
    return obj_from_char(r);
}

//  add_gplayer_using_count(uuid, delta)
static PyObject* py_add_gplayer_using_count(PyObject* self, PyObject* args) {
    (void)self;
    const char* uuid = nullptr;
    const char* uuid_owned = nullptr;
    GoInt delta;
    PyObject* uuid_obj;

    if (!PyArg_ParseTuple(args, "Oi", &uuid_obj, &delta)) return nullptr;
    uuid = py_to_cstr(uuid_obj, &uuid_owned);
    if (!uuid) return nullptr;

    AddGPlayerUsingCount((char*)uuid, delta);
    free_owned_str(uuid, uuid_owned);
    Py_RETURN_NONE;
}

//  force_release_bind_player(uuid_str)
static PyObject* py_force_release_bind_player(PyObject* self, PyObject* args) {
    (void)self;
    const char* uuid = nullptr;
    const char* uuid_owned = nullptr;
    PyObject* uuid_obj;

    if (!PyArg_ParseTuple(args, "O", &uuid_obj)) return nullptr;
    uuid = py_to_cstr(uuid_obj, &uuid_owned);
    if (!uuid) return nullptr;

    ForceReleaseBindPlayer((char*)uuid);
    free_owned_str(uuid, uuid_owned);
    Py_RETURN_NONE;
}

//  get_all_online_players() -> str|None
static PyObject* py_get_all_online_players(PyObject* self) {
    (void)self;
    char* r = GetAllOnlinePlayers();
    return obj_from_char(r);
}

//  get_all_players_pos() -> str|None
//  批量导出在线玩家坐标（原 前置_循环获取玩家坐标 的 /querytarget @a）。
//  返回 JSON 对象 {name: {x,y,z,yRot,dimension}}；无任何可用位置时返回 "{}"。
static PyObject* py_get_all_players_pos(PyObject* self) {
    (void)self;
    char* r = GetAllPlayersPos();
    return obj_from_char(r);
}

//  get_player_by_name(name) -> str|None
static PyObject* py_get_player_by_name(PyObject* self, PyObject* args) {
    (void)self;
    const char* name = nullptr;
    const char* name_owned = nullptr;
    PyObject* name_obj;

    if (!PyArg_ParseTuple(args, "O", &name_obj)) return nullptr;
    name = py_to_cstr(name_obj, &name_owned);
    if (!name) return nullptr;

    char* r = GetPlayerByName((char*)name);
    free_owned_str(name, name_owned);
    return obj_from_char(r);
}

//  get_player_by_uuid(uuid) -> str|None
static PyObject* py_get_player_by_uuid(PyObject* self, PyObject* args) {
    (void)self;
    const char* uuid = nullptr;
    const char* uuid_owned = nullptr;
    PyObject* uuid_obj;

    if (!PyArg_ParseTuple(args, "O", &uuid_obj)) return nullptr;
    uuid = py_to_cstr(uuid_obj, &uuid_owned);
    if (!uuid) return nullptr;

    char* r = GetPlayerByUUID((char*)uuid);
    free_owned_str(uuid, uuid_owned);
    return obj_from_char(r);
}

//  use_hotbar_item(slot_id) -> err_str|None
static PyObject* py_use_hotbar_item(PyObject* self, PyObject* args) {
    (void)self;
    uint8_t slot_id;
    if (!PyArg_ParseTuple(args, "B", &slot_id)) return nullptr;
    char* r = UseHotbarItem(slot_id);
    return obj_from_char(r);
}

//  rename_item_with_anvil(anvil_x, anvil_y, anvil_z, block_nemc_rid, hotbar_slot, new_name)
static PyObject* py_rename_item_with_anvil(PyObject* self, PyObject* args) {
    (void)self;
    int anvil_x, anvil_y, anvil_z;
    uint32_t block_nemc_rid;
    uint8_t hotbar_slot;
    const char* new_name = nullptr;
    const char* new_name_owned = nullptr;
    PyObject* name_obj;

    // ⚠ 格式串里的 B 是 unsigned char（单字节），必须对应 uint8_t 变量。
    int drop_item = 1;
    // 可选第 8/9 参：插件已知的该格 stack id / 数量（见 RenameItemWithAnvilEx2 的说明）。
    int expected_stack = 0;
    int expected_count = 0;
    if (!PyArg_ParseTuple(args, "iiiiBO|iii", &anvil_x, &anvil_y, &anvil_z,
                           &block_nemc_rid, &hotbar_slot, &name_obj, &drop_item,
                           &expected_stack, &expected_count)) return nullptr;
    new_name = py_to_cstr(name_obj, &new_name_owned);
    if (!new_name) return nullptr;

    // 阻塞：内部含「等容器到达」的 50ms × 30 轮轮询 + ItemStack 事务等待（最长约 1.5s）。
    // 必须释放 GIL —— 否则整个解释器停摆（收包线程里的 Python 回调、其它插件线程全被饿死）。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = RenameItemWithAnvilEx2(anvil_x, anvil_y, anvil_z, block_nemc_rid,
                               hotbar_slot, (char*)new_name,
                               (GoUint8)(drop_item ? 1 : 0),
                               (GoInt32)expected_stack,
                               (GoUint8)(expected_count > 0 ? expected_count : 0));
    Py_END_ALLOW_THREADS
    free_owned_str(new_name, new_name_owned);
    return obj_from_char(r);
}

//  rename_item_with_anvil_submit(...) -> bytes(任务 token，空串 = 提交失败)
//  参数与 rename_item_with_anvil 完全相同；只是立即返回，结果用 job_poll 取。
static PyObject* py_rename_item_with_anvil_submit(PyObject* self, PyObject* args) {
    (void)self;
    int anvil_x, anvil_y, anvil_z;
    uint32_t block_nemc_rid;
    uint8_t hotbar_slot;
    PyObject* name_obj;
    int drop_item = 1;
    if (!PyArg_ParseTuple(args, "iiiiBO|i", &anvil_x, &anvil_y, &anvil_z,
                           &block_nemc_rid, &hotbar_slot, &name_obj, &drop_item)) return nullptr;
    const char* name_owned = nullptr;
    const char* new_name = py_to_cstr(name_obj, &name_owned);
    if (!new_name) return nullptr;
    // 先把字符串拷贝进 std::string 再把 owned 释放：
    // 工作线程跑在这个函数返回之后，指针不能挂在已 free 的内存上。
    const std::string copy(new_name, strlen(new_name));
    free_owned_str(new_name, name_owned);
    const std::string token = job_submit([=]() -> std::string {
        char* r = RenameItemWithAnvilEx(anvil_x, anvil_y, anvil_z, block_nemc_rid,
                                        hotbar_slot, (char*)copy.c_str(),
                                        (GoUint8)(drop_item ? 1 : 0));
        std::string out = r ? std::string(r) : std::string();
        if (r) free(r);   // strdup_alloc 产物，本进程 free
        return out;
    });
    return PyBytes_FromStringAndSize(token.data(), (Py_ssize_t)token.size());
}

//  get_block_runtime_id(block_id) -> int
static PyObject* py_get_block_runtime_id(PyObject* self, PyObject* args) {
    (void)self;
    const char* block_id = nullptr;
    const char* block_owned = nullptr;
    PyObject* block_obj;

    if (!PyArg_ParseTuple(args, "O", &block_obj)) return nullptr;
    block_id = py_to_cstr(block_obj, &block_owned);
    if (!block_id) return nullptr;

    int32_t r = GetBlockRuntimeID((char*)block_id);
    free_owned_str(block_id, block_owned);
    return PyLong_FromLong(r);
}

//  drop_item_from_hot_bar(hotbar_slot)
static PyObject* py_drop_item_from_hot_bar(PyObject* self, PyObject* args) {
    (void)self;
    uint8_t hotbar_slot;
    if (!PyArg_ParseTuple(args, "B", &hotbar_slot)) return nullptr;
    // 阻塞：内部走 run_item_stack_txn（等 ItemStackResponse(148) 的条件变量）。
    Py_BEGIN_ALLOW_THREADS
    DropItemFromHotBar(hotbar_slot);
    Py_END_ALLOW_THREADS
    Py_RETURN_NONE;
}

//  place_command_block(option)
static PyObject* py_place_command_block(PyObject* self, PyObject* args) {
    (void)self;
    const char* option = nullptr;
    const char* option_owned = nullptr;
    PyObject* option_obj;

    if (!PyArg_ParseTuple(args, "O", &option_obj)) return nullptr;
    option = py_to_cstr(option_obj, &option_owned);
    if (!option) return nullptr;

    // 阻塞：内部 3 次重试 ×（100ms 退避 + 最长 3s 结构回读），累计可达约 9s。
    Py_BEGIN_ALLOW_THREADS
    PlaceCommandBlock((char*)option);
    Py_END_ALLOW_THREADS
    free_owned_str(option, option_owned);
    Py_RETURN_NONE;
}

//  place_command_block_submit(option) -> bytes(token)
static PyObject* py_place_command_block_submit(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* option_obj;
    if (!PyArg_ParseTuple(args, "O", &option_obj)) return nullptr;
    const char* option_owned = nullptr;
    const char* option = py_to_cstr(option_obj, &option_owned);
    if (!option) return nullptr;
    const std::string copy(option, strlen(option));
    free_owned_str(option, option_owned);
    const std::string token = job_submit([=]() -> std::string {
        // PlaceCommandBlock 返回 void：成功与否要靠调用方自己回读。
        // 这里只把「跑完了」作为完成信号，结果圆为空字符串。
        // 本 lambda 由 job_submit 的工作线程执行，那里没有 GIL。
        PlaceCommandBlock((char*)copy.c_str());  // allow-gil-blocking：job worker 无 GIL
        return std::string();
    });
    return PyBytes_FromStringAndSize(token.data(), (Py_ssize_t)token.size());
}

// request_structure(x, y, z, size_x, size_y, size_z, structure_name, timeout_ms) -> str|None
// 返回契约：失败也返回 JSON（{"success":false,"error":...}），只有内存分配
static PyObject* py_request_structure(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    int size_x, size_y, size_z;
    PyObject* name_obj = Py_None;
    int timeout_ms = 0;
    const char* name = nullptr;
    const char* name_owned = nullptr;

    // "LLL"：x/y/z 是 int64_t。⚠ 不能用 "iii"/"hhh" —— 会截断世界坐标
    //（同文件 get_block_runtime_id_by_block_pos 的历史缺陷口径）。
    if (!PyArg_ParseTuple(args, "LLLiii|Oi", &x, &y, &z,
                          &size_x, &size_y, &size_z, &name_obj, &timeout_ms)) return nullptr;

    if (name_obj && name_obj != Py_None) {
        name = py_to_cstr(name_obj, &name_owned);
        if (!name) return nullptr;
    }
    // 阻塞：等 StructureTemplateDataResponse(133) 到达或 timeout_ms 超时。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = RequestStructure(x, y, z, size_x, size_y, size_z,
                         (char*)name, timeout_ms);
    Py_END_ALLOW_THREADS
    free_owned_str(name, name_owned);
    return obj_from_char(r);
}

//  request_structure_submit(...) -> bytes(token)
static PyObject* py_request_structure_submit(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    int size_x, size_y, size_z;
    PyObject* name_obj = Py_None;
    int timeout_ms = 0;
    if (!PyArg_ParseTuple(args, "LLLiii|Oi", &x, &y, &z,
                          &size_x, &size_y, &size_z, &name_obj, &timeout_ms)) return nullptr;
    std::string nameCopy;
    if (name_obj && name_obj != Py_None) {
        const char* name_owned = nullptr;
        const char* name = py_to_cstr(name_obj, &name_owned);
        if (!name) return nullptr;
        nameCopy.assign(name, strlen(name));
        free_owned_str(name, name_owned);
    }
    const std::string token = job_submit([=]() -> std::string {
        // 工作线程执行，无 GIL。
        char* r = RequestStructure(x, y, z, size_x, size_y, size_z,  // allow-gil-blocking：job worker 无 GIL
                                   nameCopy.empty() ? (char*)nullptr : (char*)nameCopy.c_str(),
                                   timeout_ms);
        std::string out = r ? std::string(r) : std::string();
        if (r) free(r);
        return out;
    });
    return PyBytes_FromStringAndSize(token.data(), (Py_ssize_t)token.size());
}

// get_block_entity_nbt(x, y, z, timeout_ms) -> str|None
static PyObject* py_get_block_entity_nbt(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    int timeout_ms = 0;
    if (!PyArg_ParseTuple(args, "LLL|i", &x, &y, &z, &timeout_ms)) return nullptr;
    // 阻塞：内部走 1×1×1 RequestStructure（等 133 或 timeout_ms）。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = GetBlockEntityNBT(x, y, z, timeout_ms);
    Py_END_ALLOW_THREADS
    return obj_from_char(r);
}

// get_structure_request_pending_count() -> int
//   在飞的结构请求数（排障用；正常恒为 0）。
static PyObject* py_get_structure_request_pending_count(PyObject* self) {
    (void)self;
    return PyLong_FromLongLong((long long)NeoStructureRequestPendingCount());
}

// M48：方块 NBT 写入器（FFM `nbt_assigner` 的对等物）
// ⚠ 全组返回契约与 M47 一致：失败也返回 JSON（{"success":false,"error":...}），

//  block_nbt_schema(block_name) -> str|None
//  查某方块的方块实体 schema（类别 / 实体 id / 标量字段表），用于构造 NBT 前自检类型。
static PyObject* py_block_nbt_schema(PyObject* self, PyObject* args) {
    (void)self;
    const char* name = nullptr;
    const char* name_owned = nullptr;
    PyObject* name_obj;

    if (!PyArg_ParseTuple(args, "O", &name_obj)) return nullptr;
    name = py_to_cstr(name_obj, &name_owned);
    if (!name) return nullptr;

    char* r = NeoBlockNbtSchema((char*)name);
    free_owned_str(name, name_owned);
    return obj_from_char(r);
}

// write_block_actor_nbt(x, y, z, nbt_json, block_name=None) -> str|None
// ⚠ nbt_json 是必填位置参数（Python 不允许「默认值在必填之前」），block_name 才是可选。
static PyObject* py_write_block_actor_nbt(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    PyObject* json_obj;
    PyObject* name_obj = Py_None;
    const char* json = nullptr;
    const char* json_owned = nullptr;
    const char* name = nullptr;
    const char* name_owned = nullptr;

    if (!PyArg_ParseTuple(args, "LLLO|O", &x, &y, &z, &json_obj, &name_obj)) return nullptr;
    json = py_to_cstr(json_obj, &json_owned);
    if (!json) return nullptr;
    if (name_obj && name_obj != Py_None) {
        name = py_to_cstr(name_obj, &name_owned);
        if (!name) { free_owned_str(json, json_owned); return nullptr; }
    }

    // 放 GIL：NeoWriteBlockActorNbt 内部要做 JSON 解析 + NBT 构建 + 序列化，
    // 还要等 WritePacket 的 500ms 背压超时窗口。持 GIL 做这些会把进程里所有
    // Python 线程（插件主循环、网页服务）一起冻住，单条写入也能卡出明显掉帧。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = NeoWriteBlockActorNbt(x, y, z, (char*)name, (char*)json);
    Py_END_ALLOW_THREADS
    free_owned_str(json, json_owned);
    free_owned_str(name, name_owned);
    return obj_from_char(r);
}

//  write_sign_text(x, y, z, front, back, color_argb=-1,
//                  glowing=0, waxed=0, legacy=0, hanging=0) -> str|None
//  一步写完告示牌：行文本（'\n' 或 JSON 数组）+ 颜色 + 发光 + 上蜡。
static PyObject* py_write_sign_text(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    PyObject* front_obj = Py_None;
    PyObject* back_obj  = Py_None;
    int color_argb = -1, glowing = 0, waxed = 0, legacy = 0, hanging = 0;
    const char* front = nullptr;
    const char* front_owned = nullptr;
    const char* back = nullptr;
    const char* back_owned = nullptr;

    if (!PyArg_ParseTuple(args, "LLL|OOiiiii", &x, &y, &z,
                          &front_obj, &back_obj,
                          &color_argb, &glowing, &waxed, &legacy, &hanging)) {
        return nullptr;
    }
    if (front_obj && front_obj != Py_None) {
        front = py_to_cstr(front_obj, &front_owned);
        if (!front) return nullptr;
    }
    if (back_obj && back_obj != Py_None) {
        back = py_to_cstr(back_obj, &back_owned);
        if (!back) { free_owned_str(front, front_owned); return nullptr; }
    }

    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = NeoWriteSignText(x, y, z, (char*)front, (char*)back,
                         color_argb, glowing, waxed, legacy, hanging);
    Py_END_ALLOW_THREADS
    free_owned_str(front, front_owned);
    free_owned_str(back, back_owned);
    return obj_from_char(r);
}

//  write_block_actor_nbt_batch(batch_json, stop_on_error=0, delay_ms=8) -> str|None
//  批量写方块实体 NBT：一次跨语言调用写完整片牌子/箱子。
static PyObject* py_write_block_actor_nbt_batch(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* json_obj;
    int stop_on_error = 0, delay_ms = 8;
    const char* json = nullptr;
    const char* json_owned = nullptr;

    if (!PyArg_ParseTuple(args, "O|ii", &json_obj, &stop_on_error, &delay_ms)) return nullptr;
    json = py_to_cstr(json_obj, &json_owned);
    if (!json) return nullptr;

    // 放 GIL 尤其重要：一批最多 8192 条，每条之间还可能 sleep delay_ms（默认 8ms），
    // 持 GIL 睡等于把整个 Python 侧冻住几十秒 —— 插件心跳、网页控制台全部停摆。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = NeoWriteBlockActorNbtBatch(json, stop_on_error, delay_ms);
    Py_END_ALLOW_THREADS
    free_owned_str(json, json_owned);
    return obj_from_char(r);
}

//  update_structure_block(x, y, z, nbt_json) -> str|None
//  StructureBlockUpdate(90)：键名与结构方块 NBT 同名（structureName / dataField / ...）。
static PyObject* py_update_structure_block(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    PyObject* json_obj;
    const char* json = nullptr;
    const char* json_owned = nullptr;

    if (!PyArg_ParseTuple(args, "LLLO", &x, &y, &z, &json_obj)) return nullptr;
    json = py_to_cstr(json_obj, &json_owned);
    if (!json) return nullptr;

    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = NeoUpdateStructureBlock(x, y, z, (char*)json);
    Py_END_ALLOW_THREADS
    free_owned_str(json, json_owned);
    return obj_from_char(r);
}

//  update_lectern(x, y, z, page, page_count) -> str|None
//  LecternUpdate(125)。page/page_count 由 C++ 侧夹到 0..255。
static PyObject* py_update_lectern(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    int page = 0, page_count = 0;

    if (!PyArg_ParseTuple(args, "LLLii", &x, &y, &z, &page, &page_count)) return nullptr;
    return obj_from_char(NeoUpdateLectern(x, y, z, page, page_count));
}

//  toggle_crafter_slot(x, y, z, slot, disabled) -> str|None
//  PlayerToggleCrafterSlotRequest(306)：禁用/启用合成器某槽（0..8）。
static PyObject* py_toggle_crafter_slot(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    int slot = 0, disabled = 0;

    if (!PyArg_ParseTuple(args, "LLLii", &x, &y, &z, &slot, &disabled)) return nullptr;
    return obj_from_char(NeoToggleCrafterSlot(x, y, z, slot, disabled));
}

//  write_container_items(x, y, z, items_json) -> str|None
//  容器内容：走 `replaceitem block <pos> slot.container <n> ...`。
//  items_json 形如 [{"slot":0,"name":"minecraft:stone","count":1,"damage":0}, ...]
static PyObject* py_write_container_items(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    PyObject* json_obj;
    const char* json = nullptr;
    const char* json_owned = nullptr;

    if (!PyArg_ParseTuple(args, "LLLO", &x, &y, &z, &json_obj)) return nullptr;
    json = py_to_cstr(json_obj, &json_owned);
    if (!json) return nullptr;

    // 放 GIL：内部要逐槽构造 replaceitem 指令并逐条入队（每条都可能撞 500ms 背压窗口），
    // 持 GIL 会把插件主循环与网页线程一起卡住。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = NeoWriteContainerItems(x, y, z, (char*)json);
    Py_END_ALLOW_THREADS
    free_owned_str(json, json_owned);
    return obj_from_char(r);
}

//  place_nbt_block(x, y, z, block_name, block_states=None, nbt_json=None,
//                  verify=0, timeout_ms=0) -> str|None
//  一站式：setblock 放方块 -> 按类别选包写 NBT -> 可选 M47 回读校验。
static PyObject* py_place_nbt_block(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    PyObject* name_obj;
    PyObject* states_obj = Py_None;
    PyObject* json_obj = Py_None;
    int verify = 0;
    int timeout_ms = 0;
    const char* name = nullptr;
    const char* name_owned = nullptr;
    const char* states = nullptr;
    const char* states_owned = nullptr;
    const char* json = nullptr;
    const char* json_owned = nullptr;

    if (!PyArg_ParseTuple(args, "LLLO|OOii", &x, &y, &z, &name_obj,
                          &states_obj, &json_obj, &verify, &timeout_ms)) return nullptr;
    name = py_to_cstr(name_obj, &name_owned);
    if (!name) return nullptr;
    if (states_obj && states_obj != Py_None) {
        states = py_to_cstr(states_obj, &states_owned);
        if (!states) { free_owned_str(name, name_owned); return nullptr; }
    }
    if (json_obj && json_obj != Py_None) {
        json = py_to_cstr(json_obj, &json_owned);
        if (!json) {
            free_owned_str(name, name_owned);
            free_owned_str(states, states_owned);
            return nullptr;
        }
    }

    // 阻塞：内部先 setblock 等 80ms，再回读校验（累计可达 timeout_ms）。
    char* r = nullptr;
    Py_BEGIN_ALLOW_THREADS
    r = NeoPlaceNbtBlock(x, y, z, (char*)name, (char*)states, (char*)json,
                         verify, timeout_ms);
    Py_END_ALLOW_THREADS
    free_owned_str(name, name_owned);
    free_owned_str(states, states_owned);
    free_owned_str(json, json_owned);
    return obj_from_char(r);
}

//  listen_chat()
static PyObject* py_listen_chat(PyObject* self) {
    (void)self;
    ListenChat();
    Py_RETURN_NONE;
}

// listen_command_block 已删除（拉式订阅模型下线）。玩家进出用 engine 的
// on_player_list 事件，聊天 / 命令方块用 on_text（带 textType）。

//  free_mem(address)
static PyObject* py_free_mem(PyObject* self, PyObject* args) {
    (void)self;
    // ⚠ 不能用 "n"：那是 Py_ssize_t（有符整数），而这里要的是指针。
    PyObject* addr_obj;
    if (!PyArg_ParseTuple(args, "O", &addr_obj)) return nullptr;
    void* addr = PyLong_AsVoidPtr(addr_obj);
    if (!addr && PyErr_Occurred()) return nullptr;
    if (!addr) Py_RETURN_NONE;      // 空指针无事可做（free(NULL) 本就合法，但不必调）
    FreeMem(addr);
    Py_RETURN_NONE;
}

//  Vectorbuild extension helpers

// send_settings_command(cmd)
static PyObject* py_send_settings_command(PyObject* self, PyObject* args) {
    (void)self;
    const char* cmd = nullptr;
    const char* owned = nullptr;
    PyObject* obj;
    if (!PyArg_ParseTuple(args, "O", &obj)) return nullptr;
    cmd = py_to_cstr(obj, &owned);
    if (!cmd) return nullptr;
    SendSettingsCommand(cmd);
    free_owned_str(cmd, owned);
    Py_RETURN_NONE;
}

// send_py_rpc_command(json_data)
static PyObject* py_send_py_rpc_command(PyObject* self, PyObject* args) {
    (void)self;
    const char* data = nullptr;
    const char* owned = nullptr;
    PyObject* obj;
    if (!PyArg_ParseTuple(args, "O", &obj)) return nullptr;
    data = py_to_cstr(obj, &owned);
    if (!data) return nullptr;
    SendPyRpcCommand(data);
    free_owned_str(data, owned);
    Py_RETURN_NONE;
}

// set_packet_filter_mode(packet_id, enabled) -> str|None
static PyObject* py_set_packet_filter_mode(PyObject* self, PyObject* args) {
    (void)self;
    int32_t pk_id;
    uint8_t enabled;
    if (!PyArg_ParseTuple(args, "iB", &pk_id, &enabled)) return nullptr;
    char* r = SetPacketFilterMode(pk_id, enabled);
    return obj_from_char(r);
}

// translate_chunk_nbt(nbt_bytes) -> bytes or None
static PyObject* py_translate_chunk_nbt(PyObject* self, PyObject* args) {
    (void)self;
    const char* nbt = nullptr;
    const char* owned = nullptr;
    PyObject* nbt_obj;
    if (!PyArg_ParseTuple(args, "O", &nbt_obj)) return nullptr;
    Py_ssize_t nbt_len = 0;
    nbt = py_to_cstr(nbt_obj, &owned, &nbt_len);
    if (!nbt) return nullptr;
    // 用真实字节长度：原 strlen 遇二进制中的 '\0' 会提前截断（NBT 是二进制格式）
    NEOTranslateChunkNBTReturn r = TranslateChunkNBT((const uint8_t*)nbt, (int32_t)nbt_len);
    free_owned_str(nbt, owned);
    if (!r.bs || r.length <= 0) {
        if (r.bs) FreeMem(r.bs);
        Py_RETURN_NONE;
    }
    PyObject* result = PyBytes_FromStringAndSize((const char*)r.bs, r.length);
    FreeMem(r.bs);
    if (!result) return nullptr;
    return result;
}

// player_uuid(uuid_str) -> str|None
static PyObject* py_player_uuid(PyObject* self, PyObject* args) {
    (void)self;
    const char* uuid = nullptr;
    const char* owned = nullptr;
    PyObject* uuid_obj;
    if (!PyArg_ParseTuple(args, "O", &uuid_obj)) return nullptr;
    uuid = py_to_cstr(uuid_obj, &owned);
    if (!uuid) return nullptr;
    char* r = PlayerUUID(uuid);
    free_owned_str(uuid, owned);
    return obj_from_char(r);
}

// player_xuid(uuid_str) -> str|None
static PyObject* py_player_xuid(PyObject* self, PyObject* args) {
    (void)self;
    const char* uuid = nullptr;
    const char* owned = nullptr;
    PyObject* uuid_obj;
    if (!PyArg_ParseTuple(args, "O", &uuid_obj)) return nullptr;
    uuid = py_to_cstr(uuid_obj, &owned);
    if (!uuid) return nullptr;
    char* r = PlayerXUID(uuid);
    free_owned_str(uuid, owned);
    return obj_from_char(r);
}

// 单个字符 -> 防屏蔽词替换（与 前置_世界交互/safe_uuid.py 的映射表逐项一致）。
// 返回 nullptr 表示该字符不做替换。
static const char* uuid_safe_replacement(unsigned char c) {
    switch (c) {
    case '0': return "+";
    case '1': return "\xe2\x88\x92";   // −
    case '2': return "|";
    case '3': return "\xe2\x80\x93";   // –
    case '4': return "\xc3\x97";       // ×
    case '5': return "\xc3\xb7";       // ÷
    case '6': return "\xc2\xa6";       // ¦
    case '7': return "\xe2\x80\x94";   // —
    case '8': return "=";
    case '9': return "(";
    case 'a': return "<";
    case 'b': return ">";
    case 'c': return "\xe2\x81\x85";   // ⁅
    case 'd': return "\xe2\x81\x86";   // ⁆
    case 'e': return "[";
    case 'f': return "]";
    case 'g': return "\xe2\x80\xb9";   // ‹
    case 'h': return "\xe2\x80\xba";   // ›
    case 'i': return "\xe2\x8c\x88";   // ⌈
    case 'j': return "\xe2\x8c\x89";   // ⌉
    case 'k': return "{";
    case 'l': return "}";
    case 'm': return "\xc2\xab";       // «
    case 'n': return "\xc2\xbb";       // »
    case 'o': return "\xe2\x8c\x8a";   // ⌊
    case 'p': return "\xe2\x8c\x8b";   // ⌋
    case 'q': return "\xe2\x9f\xa8";   // ⟨
    case 'r': return "\xe2\x9f\xa9";   // ⟩
    case 's': return "\xe2\x9f\xa6";   // ⟦
    case 't': return "\xe2\x9f\xa7";   // ⟧
    case 'u': return "`";
    case 'v': return "\xc2\xb4";       // ´
    case 'w': return "\xe2\x9f\xaa";   // ⟪
    case 'x': return "\xe2\x9f\xab";   // ⟫
    case 'y': return "\xe2\x9f\xac";   // ⟬
    case 'z': return "\xe2\x9f\xad";   // ⟭
    case '-': return "\xe2\x86\x92";   // →
    default:  return nullptr;
    }
}

static std::string uuid_safe_string(const std::string& in) {
    std::string out;
    out.reserve(in.size() * 3);
    for (size_t i = 0; i < in.size(); i++) {
        const char* rep = uuid_safe_replacement((unsigned char)in[i]);
        if (rep) out += rep;
        else     out.push_back(in[i]);     // 非映射字符原样保留
    }
    return out;
}

// make_uuid_safe_string(uuid) -> bytes
// 下沉自 前置_世界交互/safe_uuid.py：把 36 字符 UUID 映射为不含网易屏蔽词的字符序列，
// 用于结构请求名（"mystructure:" + 安全串）。接受 str / bytes / uuid.UUID（按 str() 处理）。
static PyObject* py_make_uuid_safe_string(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* obj;
    if (!PyArg_ParseTuple(args, "O", &obj)) return nullptr;
    PyObject* s = nullptr;
    if (PyUnicode_Check(obj)) {
        s = obj;
        Py_INCREF(s);
    } else if (PyBytes_Check(obj)) {
        s = PyUnicode_FromEncodedObject(obj, "utf-8", nullptr);
        if (!s) return nullptr;
    } else {
        s = PyObject_Str(obj);              // uuid.UUID(...) -> 标准 36 字符形式
        if (!s) return nullptr;
    }
    const char* p = PyUnicode_AsUTF8(s);
    if (!p) { Py_DECREF(s); return nullptr; }
    const std::string out = uuid_safe_string(p);
    Py_DECREF(s);
    return PyBytes_FromStringAndSize(out.data(), (Py_ssize_t)out.size());
}

// load_blob_cache(hash) -> bytes
// 读 ClientCacheMissResponse(136) 入库的本地子区块 blob 缓存（原 blob_hash_holder.load_blob_cache）。
// 未命中返回空 bytes（与插件语义一致：空 bytes = 需要向服务端补拉）。
static PyObject* py_load_blob_cache(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* h;
    if (!PyArg_ParseTuple(args, "O", &h)) return nullptr;
    const unsigned long long hash = PyLong_AsUnsignedLongLong(h);
    if (hash == (unsigned long long)-1 && PyErr_Occurred()) return nullptr;
    std::vector<uint8_t> data;
    if (!SubChunkClient::GetCachedBlobCopy((uint64_t)hash, data)) {
        return PyBytes_FromStringAndSize("", 0);
    }
    return PyBytes_FromStringAndSize(reinterpret_cast<const char*>(data.data()),
                                     (Py_ssize_t)data.size());
}

// get_player_alive_state(entity_unique_id) -> int
// 1 = 存活 / 0 = 死亡 / -1 = 未知。数据源 = OnPlayerDie 事件（收包线程落表）。
static PyObject* py_get_player_alive_state(PyObject* self, PyObject* args) {
    (void)self;
    long long uid;
    if (!PyArg_ParseTuple(args, "L", &uid)) return nullptr;
    return PyLong_FromLong(NeoGetPlayerAliveState((int64_t)uid));
}

// get_block_runtime_id_by_legacy(legacy_id) -> int
static PyObject* py_get_block_runtime_id_by_legacy(PyObject* self, PyObject* args) {
    (void)self;
    int32_t legacy_id;
    if (!PyArg_ParseTuple(args, "i", &legacy_id)) return nullptr;
    int32_t r = GetBlockRuntimeIDByLegacy(legacy_id);
    return PyLong_FromLong(r);
}

// get_game_setting(key) -> str|None
static PyObject* py_get_game_setting(PyObject* self, PyObject* args) {
    (void)self;
    const char* key = nullptr;
    const char* owned = nullptr;
    PyObject* key_obj;
    if (!PyArg_ParseTuple(args, "O", &key_obj)) return nullptr;
    key = py_to_cstr(key_obj, &owned);
    if (!key) return nullptr;
    char* r = GetGameSetting(key);
    free_owned_str(key, owned);
    return obj_from_char(r);
}

// get_setting_from_server(key) -> str|None
static PyObject* py_get_setting_from_server(PyObject* self, PyObject* args) {
    (void)self;
    const char* key = nullptr;
    const char* owned = nullptr;
    PyObject* key_obj;
    if (!PyArg_ParseTuple(args, "O", &key_obj)) return nullptr;
    key = py_to_cstr(key_obj, &owned);
    if (!key) return nullptr;
    char* r = GetSettingFromServer(key);
    free_owned_str(key, owned);
    return obj_from_char(r);
}

// get_server_tps() -> dict
static PyObject* py_get_server_tps(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    NeoServerTpsReport rep;
    Py_BEGIN_ALLOW_THREADS
    NeoGetServerTpsReport(rep);
    Py_END_ALLOW_THREADS

    PyObject* d = PyDict_New();
    if (!d) return nullptr;
    auto put_bool = [&d](const char* k, bool v) {
        PyObject* o = PyBool_FromLong(v ? 1 : 0);
        if (o) { PyDict_SetItemString(d, k, o); Py_DECREF(o); }
    };
    auto put_num = [&d](const char* k, double v) {
        PyObject* o = PyFloat_FromDouble(v);
        if (o) { PyDict_SetItemString(d, k, o); Py_DECREF(o); }
    };
    auto put_avg = [&d, &put_bool, &put_num](const char* k, const NeoTpsWindowAvg& a) {
        PyObject* sub = PyDict_New();
        if (!sub) return;
        PyObject* b = PyBool_FromLong(a.ready ? 1 : 0);
        if (b) { PyDict_SetItemString(sub, "ready", b); Py_DECREF(b); }
        PyObject* t = PyFloat_FromDouble(a.tps);
        if (t) { PyDict_SetItemString(sub, "tps", t); Py_DECREF(t); }
        PyObject* m = PyFloat_FromDouble(a.mspt);
        if (m) { PyDict_SetItemString(sub, "mspt", m); Py_DECREF(m); }
        PyDict_SetItemString(d, k, sub);
        Py_DECREF(sub);
        (void)put_bool; (void)put_num;
    };

    put_bool("ready", rep.ready);
    put_num("instant", rep.instant);
    put_num("window", rep.window);
    put_num("ewma", rep.ewma);
    put_num("min", rep.min);
    put_num("max", rep.max);
    put_num("mspt", (rep.window > 0.0) ? (1000.0 / rep.window) : -1.0);
    put_avg("avg_1m", rep.avg_1m);
    put_avg("avg_5m", rep.avg_5m);
    put_avg("avg_10m", rep.avg_10m);
    return d;
}

// get_server_mspt() -> float
// = 1000 / 窗口 TPS；窗口未就绪返回 -1.0（不返回 0，0 会被误读成「每刻 0ms」）。
// 单独一个标量入口：插件每 tick 只想要一个数时，不必造整个 dict。
static PyObject* py_get_server_mspt(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    double v = 0.0;
    Py_BEGIN_ALLOW_THREADS
    v = NeoGetServerMspt();
    Py_END_ALLOW_THREADS
    return PyFloat_FromDouble(v);
}

// get_client_version() -> int
static PyObject* py_get_client_version(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetClientVersion());
}

// get_client_runtime_id() -> int
static PyObject* py_get_client_runtime_id(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetClientRuntimeID());
}

// get_client_entity_unique_id() -> str|None
static PyObject* py_get_client_entity_unique_id(PyObject* self) {
    (void)self;
    char* r = GetClientEntityUniqueID();
    return obj_from_char(r);
}

// get_client_game_mode() -> int
static PyObject* py_get_client_game_mode(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetClientGameMode());
}

// get_client_is_flying() -> int
static PyObject* py_get_client_is_flying(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetClientIsFlying());
}

// get_client_is_op() -> int
static PyObject* py_get_client_is_op(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetClientIsOp());
}

// get_block_runtime_id_by_name(block_name) -> int
static PyObject* py_get_block_runtime_id_by_name(PyObject* self, PyObject* args) {
    (void)self;
    const char* name = nullptr;
    const char* owned = nullptr;
    PyObject* name_obj;
    if (!PyArg_ParseTuple(args, "O", &name_obj)) return nullptr;
    name = py_to_cstr(name_obj, &owned);
    if (!name) return nullptr;
    int32_t r = GetBlockRuntimeIDByName(name);
    free_owned_str(name, owned);
    return PyLong_FromLong(r);
}

// get_block_runtime_id_by_block_pos(x, y, z) -> int
static PyObject* py_get_block_runtime_id_by_block_pos(PyObject* self, PyObject* args) {
    (void)self;
    int64_t x, y, z;
    // ⚠ 原格式串 "hhh" 对应 short*，只写低 2 字节；x/y/z 是 int64_t，
    //   高 6 字节保持不确定值（读未初始化值 = UB），且坐标会被静默截断到 int16。
    //   与同文件 get_block_name 一致用 "LLL"（long long ↔ int64_t，8 字节）。
    if (!PyArg_ParseTuple(args, "LLL", &x, &y, &z)) return nullptr;
    // 阻塞：本 16³ 子区块缓存未命中时同步拉取（RequestBlocks）。
    int32_t r = 0;
    Py_BEGIN_ALLOW_THREADS
    r = GetBlockRuntimeIDByBlockPos(x, y, z);
    Py_END_ALLOW_THREADS
    return PyLong_FromLong(r);
}

// try_get_block_hash(x, y, z) -> int | None
static PyObject* py_try_get_block_hash(PyObject* self, PyObject* args) {
    (void)self;
    long long x, y, z;
    if (!PyArg_ParseTuple(args, "LLL", &x, &y, &z)) return nullptr;
    uint32_t hash = 0;
    // ⚠ 必须声明在 Py_BEGIN_ALLOW_THREADS 之外：那对宏自带一层花括号作用域
    bool ok = false;
    Py_BEGIN_ALLOW_THREADS
    ok = SubChunkClient::TryGetCachedBlockHashOnly((int)x, (int)y, (int)z, hash);
    Py_END_ALLOW_THREADS
    if (!ok) Py_RETURN_NONE;
    return PyLong_FromUnsignedLong((unsigned long)hash);
}

// try_get_block_hash_batch(coords) -> list[int|None]
static PyObject* py_try_get_block_hash_batch(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* seq = nullptr;
    if (!PyArg_ParseTuple(args, "O", &seq)) return nullptr;
    PyObject* fast = PySequence_Fast(seq, "expected a sequence of (x, y, z)");
    if (!fast) return nullptr;

    const Py_ssize_t n = PySequence_Fast_GET_SIZE(fast);
    std::vector<int32_t> xs, ys, zs;
    xs.reserve((size_t)n); ys.reserve((size_t)n); zs.reserve((size_t)n);
    bool flat = false;   // 扁平三元组（长度是 3 的倍数且元素是数）：调用方省一次 tuple 分配
    PyObject** items = PySequence_Fast_ITEMS(fast);
    if (n > 0 && n % 3 == 0 && PyLong_Check(items[0])) flat = true;

    if (flat) {
        for (Py_ssize_t i = 0; i + 2 < n; i += 3) {
            long long x = PyLong_AsLongLong(items[i]);
            long long y = PyLong_AsLongLong(items[i + 1]);
            long long z = PyLong_AsLongLong(items[i + 2]);
            if (x == -1 && PyErr_Occurred()) { Py_DECREF(fast); return nullptr; }
            xs.push_back((int32_t)x); ys.push_back((int32_t)y); zs.push_back((int32_t)z);
        }
    } else {
        for (Py_ssize_t i = 0; i < n; ++i) {
            PyObject* t = items[i];
            if (!PyTuple_Check(t) || PyTuple_GET_SIZE(t) != 3) {
                Py_DECREF(fast);
                PyErr_SetString(PyExc_TypeError, "each entry must be a (x, y, z) tuple");
                return nullptr;
            }
            long long x = PyLong_AsLongLong(PyTuple_GET_ITEM(t, 0));
            long long y = PyLong_AsLongLong(PyTuple_GET_ITEM(t, 1));
            long long z = PyLong_AsLongLong(PyTuple_GET_ITEM(t, 2));
            if (PyErr_Occurred()) { Py_DECREF(fast); return nullptr; }
            xs.push_back((int32_t)x); ys.push_back((int32_t)y); zs.push_back((int32_t)z);
        }
    }
    Py_DECREF(fast);

    const size_t count = xs.size();
    std::vector<uint32_t> out(count, 0);
    std::vector<uint8_t> known(count, 0);
    if (count) {
        Py_BEGIN_ALLOW_THREADS
        SubChunkClient::TryGetCachedBlockHashBatch(xs.data(), ys.data(), zs.data(),
                                                   count, out.data(), known.data());
        Py_END_ALLOW_THREADS
    }

    PyObject* result = PyList_New((Py_ssize_t)count);
    if (!result) return nullptr;
    for (size_t i = 0; i < count; ++i) {
        PyObject* v = nullptr;
        if (known[i]) {
            v = PyLong_FromUnsignedLong((unsigned long)out[i]);
        } else {
            v = Py_None;
            Py_INCREF(v);   // 不用 Py_NewRef：本工程的 Python 头文件可能是 3.8/3.9
        }
        if (!v) { Py_DECREF(result); return nullptr; }
        PyList_SET_ITEM(result, (Py_ssize_t)i, v);
    }
    return result;
}

// block_hash_by_name_and_states(name, states_json) -> int|None
// **真实的空状态**，必须与注册表里 states 为空的条目精确匹配（否则 chest 之类
static PyObject* py_block_hash_by_name_and_states(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* name_obj = nullptr;
    PyObject* states_obj = Py_None;
    if (!PyArg_ParseTuple(args, "O|O", &name_obj, &states_obj)) return nullptr;
    const char* name_owned = nullptr;
    const char* name = py_to_cstr(name_obj, &name_owned);
    if (!name) return nullptr;

    uint32_t hash = 0;
    bool ok = false;
    if (states_obj == Py_None) {
        ok = TryGetBlockRuntimeIDByNameAndStates(name, nullptr, hash);
    } else {
        const char* states_owned = nullptr;
        const char* states = py_to_cstr(states_obj, &states_owned);
        if (!states) { free_owned_str(name, name_owned); return nullptr; }
        ok = TryGetBlockRuntimeIDByNameAndStates(name, states, hash);
        free_owned_str(states, states_owned);
    }
    free_owned_str(name, name_owned);
    if (!ok) Py_RETURN_NONE;
    return PyLong_FromUnsignedLong((unsigned long)hash);
}

// get_block_position(runtime_id) -> str|None
static PyObject* py_get_block_position(PyObject* self, PyObject* args) {
    (void)self;
    int32_t runtime_id;
    if (!PyArg_ParseTuple(args, "i", &runtime_id)) return nullptr;
    char* r = GetBlockPosition(runtime_id);
    return obj_from_char(r);
}

// get_player_pos() -> str|None
static PyObject* py_get_player_pos(PyObject* self) {
    (void)self;
    char* r = GetPlayerPos();
    return obj_from_char(r);
}

// get_player_rot() -> str|None
static PyObject* py_get_player_rot(PyObject* self) {
    (void)self;
    char* r = GetPlayerRot();
    return obj_from_char(r);
}

// get_player_yaw() -> float
static PyObject* py_get_player_yaw(PyObject* self) {
    (void)self;
    return PyFloat_FromDouble(GetPlayerYaw());
}

// get_player_pitch() -> float
static PyObject* py_get_player_pitch(PyObject* self) {
    (void)self;
    return PyFloat_FromDouble(GetPlayerPitch());
}

// get_player_on_ground() -> int
static PyObject* py_get_player_on_ground(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetPlayerOnGround());
}

// get_player_is_creative() -> int
static PyObject* py_get_player_is_creative(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetPlayerIsCreative());
}

// get_player_is_sneaking() -> int
static PyObject* py_get_player_is_sneaking(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetPlayerIsSneaking());
}

// get_player_is_sprinting() -> int
static PyObject* py_get_player_is_sprinting(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetPlayerIsSprinting());
}

// get_player_health() -> float
static PyObject* py_get_player_health(PyObject* self) {
    (void)self;
    return PyFloat_FromDouble(GetPlayerHealth());
}

// get_player_air() -> int
static PyObject* py_get_player_air(PyObject* self) {
    (void)self;
    return PyLong_FromLong(GetPlayerAir());
}

// get_entity_pos(entity_unique_id) -> str|None
static PyObject* py_get_entity_pos(PyObject* self, PyObject* args) {
    (void)self;
    int64_t eid;
    if (!PyArg_ParseTuple(args, "L", &eid)) return nullptr;
    char* r = GetEntityPos(eid);
    return obj_from_char(r);
}

// ---- SetActorData(39) 实体元数据（数据源：ActorDataStore）----
// get_actor_data_flag(runtime_id, key, bit) -> bool
//   key 取 EntityDataKey*（默认 0 = Flags），bit 取 EntityDataFlag*
static PyObject* py_get_actor_data_flag(PyObject* self, PyObject* args) {
    (void)self;
    int64_t rid;
    unsigned int key = 0;    // 默认 EntityDataKeyFlags = 0
    unsigned int bit = 0;
    if (!PyArg_ParseTuple(args, "L|II", &rid, &key, &bit)) return nullptr;
    return PyBool_FromLong(NeoGetActorDataFlag(rid, key, bit));
}

// get_actor_data_number(runtime_id, key) -> float
static PyObject* py_get_actor_data_number(PyObject* self, PyObject* args) {
    (void)self;
    int64_t rid;
    unsigned int key = 0;
    if (!PyArg_ParseTuple(args, "LI", &rid, &key)) return nullptr;
    return PyFloat_FromDouble(NeoGetActorDataNumber(rid, key));
}

// get_actor_data_string(runtime_id, key) -> bytes|None
static PyObject* py_get_actor_data_string(PyObject* self, PyObject* args) {
    (void)self;
    int64_t rid;
    unsigned int key = 0;
    if (!PyArg_ParseTuple(args, "LI", &rid, &key)) return nullptr;
    return obj_from_char(NeoGetActorDataString(rid, key));
}

// has_actor_data(runtime_id) -> bool
static PyObject* py_has_actor_data(PyObject* self, PyObject* args) {
    (void)self;
    int64_t rid;
    if (!PyArg_ParseTuple(args, "L", &rid)) return nullptr;
    return PyBool_FromLong(NeoHasActorData(rid));
}

// get_entity_rot(entity_unique_id) -> str|None
static PyObject* py_get_entity_rot(PyObject* self, PyObject* args) {
    (void)self;
    int64_t eid;
    if (!PyArg_ParseTuple(args, "L", &eid)) return nullptr;
    char* r = GetEntityRot(eid);
    return obj_from_char(r);
}

// get_entity_hp(entity_unique_id) -> float
static PyObject* py_get_entity_hp(PyObject* self, PyObject* args) {
    (void)self;
    int64_t eid;
    if (!PyArg_ParseTuple(args, "L", &eid)) return nullptr;
    return PyFloat_FromDouble(GetEntityHP(eid));
}

// get_entity_lif(entity_unique_id) -> int
static PyObject* py_get_entity_lif(PyObject* self, PyObject* args) {
    (void)self;
    int64_t eid;
    if (!PyArg_ParseTuple(args, "L", &eid)) return nullptr;
    return PyLong_FromLong(GetEntityLif(eid));
}

// get_entity_unique_id(runtime_id) -> str|None
static PyObject* py_get_entity_unique_id(PyObject* self, PyObject* args) {
    (void)self;
    int32_t rid;
    if (!PyArg_ParseTuple(args, "i", &rid)) return nullptr;
    char* r = GetEntityUniqueID(rid);
    return obj_from_char(r);
}

// get_entity_runtime_id_by_uuid(entity_unique_id) -> int
static PyObject* py_get_entity_runtime_id_by_uuid(PyObject* self, PyObject* args) {
    (void)self;
    const char* euid = nullptr;
    const char* owned = nullptr;
    PyObject* euid_obj;
    if (!PyArg_ParseTuple(args, "O", &euid_obj)) return nullptr;
    euid = py_to_cstr(euid_obj, &owned);
    if (!euid) return nullptr;
    int32_t r = GetEntityRuntimeIDByUUID(euid);
    free_owned_str(euid, owned);
    return PyLong_FromLong(r);
}

// neo_complete_command_output(retriever_id, cmd_output_json)
static PyObject* py_neo_complete_command_output(PyObject* self, PyObject* args) {
    (void)self;
    const char* rid = nullptr, *json = nullptr;
    const char* rid_owned = nullptr, *json_owned = nullptr;
    PyObject* rid_obj, *json_obj;
    if (!PyArg_ParseTuple(args, "OO", &rid_obj, &json_obj)) return nullptr;
    rid = py_to_cstr(rid_obj, &rid_owned);
    if (!rid) return nullptr;
    json = py_to_cstr(json_obj, &json_owned);
    if (!json) { free_owned_str(rid, rid_owned); return nullptr; }
    neo_complete_command_output(rid, json);
    free_owned_str(rid, rid_owned);
    free_owned_str(json, json_owned);
    Py_RETURN_NONE;
}

//  队列（event_poll / omit_event / consume_*）。事件统一由 engine 推送。

static PyObject* py_omega_api_version(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    return PyLong_FromLong((long)OmegaAPIVersion());
}

// py_consume_player_change / py_consume_soft_data / py_consume_soft_call。
// 事件统一由 engine 推送（on_text / on_player_list / on_command_output / on_any_packet）。

//  Method table
static PyMethodDef NeoLibMethods[] = {
    // ---- neomega 能力位声明 ----
    // 事件统一由 engine 推送。
    {"omega_api_version",        (PyCFunction)py_omega_api_version,        METH_NOARGS,  ""},

    // Commands
    {"send_websocket_command_need_response", (PyCFunction)py_send_ws_cmd_need_resp, METH_VARARGS, ""},
    {"send_player_command_need_response",    (PyCFunction)py_send_player_cmd_need_resp, METH_VARARGS, ""},
    {"send_websocket_command_omit_response", (PyCFunction)py_send_ws_cmd_omit_resp, METH_VARARGS, ""},
    {"send_player_command_omit_response",    (PyCFunction)py_send_player_cmd_omit_resp, METH_VARARGS, ""},
    {"send_wo_command",                      (PyCFunction)py_send_wo_command,       METH_VARARGS, ""},

    // Packets
    {"send_game_packet",          (PyCFunction)py_send_game_packet,          METH_VARARGS, ""},
    {"send_json_game_packet",     (PyCFunction)py_send_json_game_packet,     METH_VARARGS, ""},
    {"send_msgpack_game_packet",  (PyCFunction)py_send_msgpack_game_packet,  METH_VARARGS, ""},
    {"send_custom_game_packet",   (PyCFunction)py_send_custom_game_packet,   METH_VARARGS, ""},
    {"send_bytes_game_packet",    (PyCFunction)py_send_bytes_game_packet,    METH_VARARGS, ""},
    {"listen_all_packets",        (PyCFunction)py_listen_all_packets,        METH_NOARGS,  ""},
    {"reset_listen_packets_status", (PyCFunction)py_reset_listen_packets_status, METH_NOARGS, ""},
    {"get_packet_name_id_mapping",(PyCFunction)py_get_packet_name_id_mapping,METH_NOARGS,  ""},

    // Bot / player info
    {"get_client_maintained_bot_basic_info", (PyCFunction)py_get_client_bot_basic_info, METH_NOARGS, ""},
    {"get_client_maintained_extend_info",    (PyCFunction)py_get_client_extend_info,    METH_NOARGS, ""},
    {"add_gplayer_using_count",              (PyCFunction)py_add_gplayer_using_count,   METH_VARARGS, ""},
    {"force_release_bind_player",            (PyCFunction)py_force_release_bind_player, METH_VARARGS, ""},
    {"get_all_online_players",               (PyCFunction)py_get_all_online_players,    METH_NOARGS, ""},
    {"get_all_players_pos",                  (PyCFunction)py_get_all_players_pos,       METH_NOARGS,
     "get_all_players_pos() -> str — 批量在线玩家坐标 {name:{x,y,z,yRot,dimension}}（原 前置_循环获取玩家坐标）"},
    {"get_player_by_name",                   (PyCFunction)py_get_player_by_name,        METH_VARARGS, ""},
    {"get_player_by_uuid",                   (PyCFunction)py_get_player_by_uuid,        METH_VARARGS, ""},

    // Bot actions
    {"use_hotbar_item",         (PyCFunction)py_use_hotbar_item,         METH_VARARGS, ""},
    {"rename_item_with_anvil",  (PyCFunction)py_rename_item_with_anvil,  METH_VARARGS, ""},
    {"rename_item_with_anvil_submit", (PyCFunction)py_rename_item_with_anvil_submit, METH_VARARGS, ""},
    {"get_block_runtime_id",    (PyCFunction)py_get_block_runtime_id,    METH_VARARGS, ""},
    {"drop_item_from_hot_bar",  (PyCFunction)py_drop_item_from_hot_bar,  METH_VARARGS, ""},
    {"place_command_block",     (PyCFunction)py_place_command_block,     METH_VARARGS, ""},
    {"place_command_block_submit", (PyCFunction)py_place_command_block_submit, METH_VARARGS, ""},
    {"request_structure_submit",  (PyCFunction)py_request_structure_submit,  METH_VARARGS, ""},
    {"job_poll",                  (PyCFunction)py_job_poll,                  METH_VARARGS, ""},
    {"job_pending",               (PyCFunction)py_job_pending,               METH_NOARGS,  ""},
    {"listen_chat",             (PyCFunction)py_listen_chat,             METH_NOARGS, ""},
    {"free_mem",                (PyCFunction)py_free_mem,                METH_VARARGS, "Free memory allocated by NeoLib"},

    // Vectorbuild extensions
    {"send_settings_command",           (PyCFunction)py_send_settings_command,           METH_VARARGS, ""},
    {"send_py_rpc_command",             (PyCFunction)py_send_py_rpc_command,             METH_VARARGS, ""},
    {"set_packet_filter_mode",          (PyCFunction)py_set_packet_filter_mode,          METH_VARARGS, ""},
    {"translate_chunk_nbt",             (PyCFunction)py_translate_chunk_nbt,             METH_VARARGS, ""},
    {"make_uuid_safe_string",           (PyCFunction)py_make_uuid_safe_string,           METH_VARARGS,
     "make_uuid_safe_string(uuid) -> bytes — UUID 映射为网易屏蔽词安全串（原 前置_世界交互）"},
    {"load_blob_cache",                 (PyCFunction)py_load_blob_cache,                 METH_VARARGS,
     "load_blob_cache(hash) -> bytes — 读本地子区块 blob 缓存；未命中返回空 bytes"},
    {"get_player_alive_state",          (PyCFunction)py_get_player_alive_state,          METH_VARARGS,
     "get_player_alive_state(entity_unique_id) -> int — 1=存活 / 0=死亡 / -1=未知"},
    {"player_uuid",                     (PyCFunction)py_player_uuid,                     METH_VARARGS, ""},
    {"player_xuid",                     (PyCFunction)py_player_xuid,                     METH_VARARGS, ""},
    {"get_block_runtime_id_by_legacy",  (PyCFunction)py_get_block_runtime_id_by_legacy,  METH_VARARGS, ""},
    {"get_game_setting",                (PyCFunction)py_get_game_setting,                METH_VARARGS, ""},
    {"get_setting_from_server",         (PyCFunction)py_get_setting_from_server,         METH_VARARGS, ""},
    {"get_client_version",              (PyCFunction)py_get_client_version,              METH_NOARGS,  ""},
    {"get_client_runtime_id",           (PyCFunction)py_get_client_runtime_id,           METH_NOARGS,  ""},
    {"get_client_entity_unique_id",     (PyCFunction)py_get_client_entity_unique_id,     METH_NOARGS,  ""},
    {"get_client_game_mode",            (PyCFunction)py_get_client_game_mode,            METH_NOARGS,  ""},
    {"get_client_is_flying",            (PyCFunction)py_get_client_is_flying,            METH_NOARGS,  ""},
    {"get_client_is_op",                (PyCFunction)py_get_client_is_op,                METH_NOARGS,
     "get_client_is_op() -> int — -1=尚未同步(未知) / 0=无 OP / 1=有 OP"},
    {"get_block_runtime_id_by_name",    (PyCFunction)py_get_block_runtime_id_by_name,    METH_VARARGS, ""},
    {"get_block_runtime_id_by_block_pos",(PyCFunction)py_get_block_runtime_id_by_block_pos, METH_VARARGS, ""},
    {"try_get_block_hash",              (PyCFunction)py_try_get_block_hash,              METH_VARARGS,
     "try_get_block_hash(x, y, z) -> int|None — 只查本地缓存，不发网络请求（0=空气，None=未知）"},
    {"try_get_block_hash_batch",        (PyCFunction)py_try_get_block_hash_batch,        METH_VARARGS,
     "try_get_block_hash_batch(coords) -> list[int|None] — 批量版，语义同 try_get_block_hash，一次加锁"},
    {"block_hash_by_name_and_states",   (PyCFunction)py_block_hash_by_name_and_states,   METH_VARARGS,
     "block_hash_by_name_and_states(name, states_json=None) -> int|None — (名,状态) 转服务端 palette hash"},
    {"get_server_tps",                  (PyCFunction)py_get_server_tps,                  METH_NOARGS,
     "get_server_tps() -> dict — {ready, instant, window, ewma, min, max, mspt, avg_1m/5m/10m}"},
    {"get_server_mspt",                 (PyCFunction)py_get_server_mspt,                 METH_NOARGS,
     "get_server_mspt() -> float — 1000/窗口TPS；窗口未就绪返回 -1.0"},
    {"get_block_position",              (PyCFunction)py_get_block_position,              METH_VARARGS, ""},
    {"get_player_pos",                  (PyCFunction)py_get_player_pos,                  METH_NOARGS,  ""},
    {"get_player_rot",                  (PyCFunction)py_get_player_rot,                  METH_NOARGS,  ""},
    {"get_player_yaw",                  (PyCFunction)py_get_player_yaw,                  METH_NOARGS,  ""},
    {"get_player_pitch",                (PyCFunction)py_get_player_pitch,                METH_NOARGS,  ""},
    {"get_player_on_ground",            (PyCFunction)py_get_player_on_ground,            METH_NOARGS,  ""},
    {"get_player_is_creative",          (PyCFunction)py_get_player_is_creative,          METH_NOARGS,  ""},
    {"get_player_is_sneaking",          (PyCFunction)py_get_player_is_sneaking,          METH_NOARGS,  ""},
    {"get_player_is_sprinting",         (PyCFunction)py_get_player_is_sprinting,         METH_NOARGS,  ""},
    {"get_player_health",               (PyCFunction)py_get_player_health,               METH_NOARGS,  ""},
    {"get_player_air",                  (PyCFunction)py_get_player_air,                  METH_NOARGS,  ""},
    {"get_entity_pos",                  (PyCFunction)py_get_entity_pos,                  METH_VARARGS, ""},
    {"get_entity_rot",                  (PyCFunction)py_get_entity_rot,                  METH_VARARGS, ""},
    {"get_entity_hp",                   (PyCFunction)py_get_entity_hp,                   METH_VARARGS, ""},
    {"get_entity_lif",                  (PyCFunction)py_get_entity_lif,                  METH_VARARGS, ""},
    {"get_entity_unique_id",            (PyCFunction)py_get_entity_unique_id,            METH_VARARGS, ""},
    {"get_entity_runtime_id_by_uuid",   (PyCFunction)py_get_entity_runtime_id_by_uuid,   METH_VARARGS, ""},
    {"neo_complete_command_output",     (PyCFunction)py_neo_complete_command_output,     METH_VARARGS, ""},

    // M47：结构请求（132/133）—— 协议里读方块实体 NBT 的唯一路径
    {"request_structure",                  (PyCFunction)py_request_structure,                  METH_VARARGS, ""},
    {"get_block_entity_nbt",               (PyCFunction)py_get_block_entity_nbt,               METH_VARARGS, ""},
    {"get_structure_request_pending_count",(PyCFunction)py_get_structure_request_pending_count,METH_NOARGS,  ""},

    // M48：方块 NBT 写入器（FFM `nbt_assigner` 的对等物）
    {"block_nbt_schema",       (PyCFunction)py_block_nbt_schema,       METH_VARARGS, ""},
    {"write_block_actor_nbt",  (PyCFunction)py_write_block_actor_nbt,  METH_VARARGS, ""},
    {"write_sign_text",        (PyCFunction)py_write_sign_text,        METH_VARARGS, ""},
    {"write_block_actor_nbt_batch", (PyCFunction)py_write_block_actor_nbt_batch, METH_VARARGS, ""},
    {"update_structure_block", (PyCFunction)py_update_structure_block, METH_VARARGS, ""},
    {"update_lectern",          (PyCFunction)py_update_lectern,         METH_VARARGS, ""},
    {"toggle_crafter_slot",    (PyCFunction)py_toggle_crafter_slot,    METH_VARARGS, ""},
    {"write_container_items",  (PyCFunction)py_write_container_items,  METH_VARARGS, ""},
    {"place_nbt_block",        (PyCFunction)py_place_nbt_block,        METH_VARARGS, ""},

    // SetActorData(39)：实体元数据查询（潜行/疾跑/着火/名称/空气值…）
    {"has_actor_data",         (PyCFunction)py_has_actor_data,         METH_VARARGS, ""},
    {"get_actor_data_flag",    (PyCFunction)py_get_actor_data_flag,    METH_VARARGS, ""},
    {"get_actor_data_number",  (PyCFunction)py_get_actor_data_number,  METH_VARARGS, ""},
    {"get_actor_data_string",  (PyCFunction)py_get_actor_data_string,  METH_VARARGS, ""},

    {NULL, NULL, 0, NULL}
};

//  Module definition
#if PY_MAJOR_VERSION >= 3
static struct PyModuleDef neolibmodule = {
    PyModuleDef_HEAD_INIT,
    "neolib",
    "NeoLib Python binding - bridge to neomega-core",
    -1,
    NeoLibMethods
};
#endif

//  Module init
extern "C" {
#if PY_MAJOR_VERSION >= 3
PyMODINIT_FUNC PyInit_neolib(void) {
    return PyModule_Create(&neolibmodule);
}
#else
PyMODINIT_FUNC initneolib(void) {
    Py_InitModule("neolib", NeoLibMethods);
}
#endif
}

//  engine.cpp 调用的 C helper stubs —— engine 向 neolib 推送运行时事件的钩子。
//  非阻塞 no-op 兜底，保证链接通过。
#include <stdint.h>
#include <vector>

static std::vector<std::string> g_player_names;
static std::vector<int64_t>   g_player_rids;

// Helper: convert C string to PyObject* (PyUnicode in Py3, PyString in Py2)
static inline PyObject* to_pystr(const char* s) {
    if (!s) return PyUnicode_FromString("");
#if PY_MAJOR_VERSION >= 3
    return PyUnicode_FromString(s);
#else
    return PyString_FromString(s);
#endif
}

extern "C" {

void neolib_update_player_list(int32_t count,
                               const char** names,
                               const int64_t* runtime_ids,
                               const char** uuids,
                               const char** xuids,
                               const int64_t* entity_unique_ids) {
    g_player_names.clear();
    g_player_rids.clear();
    for (int32_t i = 0; i < count; i++) {
        g_player_names.push_back(names ? (names[i] ? names[i] : "") : "");
        g_player_rids.push_back(runtime_ids ? runtime_ids[i] : 0);
    }
    // 此函数可能从非 Python 线程调用，在调用任何 Python C API 前必须确保持有 GIL。
    // S53：必须先确认解释器仍存活 —— 进程退出时（Py_Finalize 之后）收包/事件线程
    if (!Py_IsInitialized()) return;
    PyGILState_STATE gstate = PyGILState_Ensure();
    // Build JSON-like PyObject dict: { "count": N, "players": [ {"name":.., "rid":.., "uuid":.., "xuid":.., "euid":..}, ... ] }
    PyObject* players = PyList_New(0);
    if (!players) { PyGILState_Release(gstate); return; }
    for (int32_t i = 0; i < count; i++) {
        PyObject* p = PyDict_New();
        if (!p) { Py_DECREF(players); PyGILState_Release(gstate); return; }
        // PyDict_SetItemString 不窃取 value 引用：必须用临时变量 + DECREF，
        // 原实现让 to_pystr/PyLong_FromLongLong 的新引用全部泄漏
        // （玩家进出时高频调用，泄漏随事件次数线性增长）
        PyObject* v_name = to_pystr(names ? names[i] : "");
        if (v_name) { PyDict_SetItemString(p, "name", v_name); Py_DECREF(v_name); }
        PyObject* v_rid = PyLong_FromLongLong(runtime_ids ? runtime_ids[i] : 0);
        if (v_rid) { PyDict_SetItemString(p, "rid", v_rid); Py_DECREF(v_rid); }
        PyObject* v_uuid = to_pystr(uuids ? uuids[i] : "");
        if (v_uuid) { PyDict_SetItemString(p, "uuid", v_uuid); Py_DECREF(v_uuid); }
        PyObject* v_xuid = to_pystr(xuids ? xuids[i] : "");
        if (v_xuid) { PyDict_SetItemString(p, "xuid", v_xuid); Py_DECREF(v_xuid); }
        PyObject* v_euid = PyLong_FromLongLong(entity_unique_ids ? entity_unique_ids[i] : 0);
        if (v_euid) { PyDict_SetItemString(p, "euid", v_euid); Py_DECREF(v_euid); }
        PyList_Append(players, p);
        Py_DECREF(p);
    }
    PyObject* evt = PyDict_New();
    if (evt) {
        PyObject* v_count = PyLong_FromLong(count);
        if (v_count) { PyDict_SetItemString(evt, "count", v_count); Py_DECREF(v_count); }
        PyDict_SetItemString(evt, "players", players);
        // Wrap dict in a list so trigger_event receives it as a single argument
        PyObject* arg_list = PyList_New(1);
        if (arg_list) {
            // PyList_SetItem **窃取** evt 的引用：列表析构时会 DECREF 它。
            // 因此这里必须把 evt 置空，结束处的 Py_XDECREF(evt) 才不会在
            // 已经释放的对象上再减一次引用计数（引用计数下溢 → 堆损坏）。
            PyList_SetItem(arg_list, 0, evt);
            evt = nullptr;
            trigger_event("neolib.player_list_update", arg_list);
            Py_DECREF(arg_list);
        }
        // arg_list 分配失败时 evt 仍由本函数持有，这里统一归还。
        Py_XDECREF(evt);
    }
    Py_DECREF(players);
    PyGILState_Release(gstate);
}

void neolib_update_player_list_simple(int32_t count,
                                      const char** names,
                                      const int64_t* runtime_ids) {
    g_player_names.clear();
    g_player_rids.clear();
    for (int32_t i = 0; i < count; i++) {
        g_player_names.push_back(names ? (names[i] ? names[i] : "") : "");
        g_player_rids.push_back(runtime_ids ? runtime_ids[i] : 0);
    }
    // 此函数可能从非 Python 线程（HandlePacket/ThreadHandle）调用，
    // 在调用任何 Python C API 前必须确保持有 GIL。
    // S53：解释器已终局（Py_IsInitialized()==0）时直接返回，原因同上一个入口。
    if (!Py_IsInitialized()) return;
    PyGILState_STATE gstate = PyGILState_Ensure();
    PyObject* players = PyList_New(0);
    if (!players) { PyGILState_Release(gstate); return; }
    for (int32_t i = 0; i < count; i++) {
        PyObject* p = PyDict_New();
        if (!p) { Py_DECREF(players); PyGILState_Release(gstate); return; }
        // PyDict_SetItemString 不窃取 value 引用，需临时变量 + DECREF
        PyObject* v_name = to_pystr(names ? names[i] : "");
        if (v_name) { PyDict_SetItemString(p, "name", v_name); Py_DECREF(v_name); }
        PyObject* v_rid = PyLong_FromLongLong(runtime_ids ? runtime_ids[i] : 0);
        if (v_rid) { PyDict_SetItemString(p, "rid", v_rid); Py_DECREF(v_rid); }
        PyList_Append(players, p);
        Py_DECREF(p);
    }
    PyObject* evt = PyDict_New();
    if (evt) {
        PyObject* v_count = PyLong_FromLong(count);
        if (v_count) { PyDict_SetItemString(evt, "count", v_count); Py_DECREF(v_count); }
        PyDict_SetItemString(evt, "players", players);
        // Wrap dict in a list so trigger_event receives it as a single argument
        PyObject* arg_list = PyList_New(1);
        if (arg_list) {
            // 同 neolib_update_player_list：PyList_SetItem 窃取引用，
            // 置空 evt 才能让结束处的 Py_XDECREF(evt) 不构成二次释放。
            PyList_SetItem(arg_list, 0, evt);
            evt = nullptr;
            trigger_event("neolib.player_list_simple", arg_list);
            Py_DECREF(arg_list);
        }
        Py_XDECREF(evt);
    }
    Py_DECREF(players);
    PyGILState_Release(gstate);
}

void neolib_notify_player_leave(const char* uuid) {
    // 同步到原生状态表，使 neolib.player_online(uuid) 立即反映离线
    if (uuid && *uuid) NeoSetPlayerOnline(uuid, 0);
    PythonEventEngine e;
    e.trigger("neolib.player_leave", uuid ? uuid : "");
}

void neolib_notify_command_response(const char* retriever_id, const char* output_json) {
    // 同时写入两个通道：
    //   ① 旧查询队列 -> prism.wait_cmd / is_cmd_success
    //   ② 拉式事件队列 -> ToolDelta neo_conn.py 的 CommandResponseCB（按 retrieverID 匹配回调）
    NeoPushCommandOutput(retriever_id ? retriever_id : "", 1u,
                         output_json ? output_json : "[]");
    PythonEventEngine e;
    e.trigger("neolib.command_response", retriever_id ? retriever_id : "",
              output_json ? output_json : "");
}

void neolib_notify_chat_message(const char* player, const char* msg) {
    // 同时写入消费队列：prism.wait_msg 依赖 ConsumeChat
    NeoPushChat(player ? player : "", msg ? msg : "");
    PythonEventEngine e;
    e.trigger("neolib.chat_message", player ? player : "", msg ? msg : "");
}

void neolib_notify_player_change(const char* action_json) {
    PythonEventEngine e;
    e.trigger("neolib.player_change", action_json ? action_json : "");
}

// ===== New notification functions for enhanced protocol =====
void neolib_notify_chunk_radius_updated(int32_t radius) {
    PythonEventEngine e;
    e.trigger("neolib.chunk_radius_updated", radius);
}

void neolib_notify_dimension_changed(uint8_t mode, bool reset_inventory, double x, double y, double z) {
    // 同步到原生状态：本地玩家维度 + 位置
    NeoSetLocalPlayerPos(x, y, z, (int32_t)mode);
    PythonEventEngine e;
    e.trigger("neolib.dimension_changed", mode, reset_inventory, x, y, z);
}

void neolib_notify_entity_spawn(int64_t entity_unique_id, int64_t entity_runtime_id, const char* entity_type) {
    // ⚠ 本轮修缺陷：原先这里调 NeoUpsertEntity(…,0,0,0,0,0)，会**覆盖**调用方
    NeoEnsureEntity(entity_unique_id, entity_runtime_id, entity_type ? entity_type : "");
    PythonEventEngine e;
    e.trigger("neolib.entity_spawn", entity_unique_id, entity_runtime_id, entity_type ? entity_type : "");
}

void neolib_notify_entity_despawn(int64_t entity_unique_id) {
    NeoRemoveEntity(entity_unique_id);
    PythonEventEngine e;
    e.trigger("neolib.entity_despawn", entity_unique_id);
}

void neolib_notify_token_refresh(const char* new_token) {
    PythonEventEngine e;
    e.trigger("neolib.token_refresh", new_token ? new_token : "");
}

void neolib_notify_player_die(const char* player, int64_t entity_unique_id, uint8_t died) {
    // 与 前置_玩家死亡检测 的 listen_player_die / listen_player_respawn 对齐：
    // 同一份 OnPlayerDie 事件按 die 位分派为死亡 / 重生两个事件名。
    PythonEventEngine e;
    if (died) e.trigger("on_player_die", player ? player : "", entity_unique_id);
    else      e.trigger("on_player_respawn", player ? player : "", entity_unique_id);
}

} // extern "C"
