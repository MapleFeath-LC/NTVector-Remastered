// engine_query.cpp —— engine 模块的命令式查询接口
// （背包 / 物品数量 / 玩家坐标），从 engine.cpp 拆出。
#include <Python.h>
#include <chrono>
#include <cstdint>
#include <string>

#include <json/json.h>

#include "NeoLib.h"
#include "py_tooldelta_shared.h"
#include "engine_module_parts.h"
#include "engine_internal.h"

//  命令式查询（背包 / 物品数量 / 玩家坐标）
//  参考实现走的是「发命令 -> 等 CommandOutput -> 解析 Parameters」，
//  而不是读 InventoryContent 缓存：背包内容只在打开容器时才会下发。
//  命令用 automationplayer origin（不回显聊天）。

extern "C" void FreeMem(void* p);

// 从 OutputMessages[*].Parameters 里取第一个以 '{' 开头的字符串（命令返回的 JSON 体）。
static std::string engine_first_json_param(const Json::Value& root) {
    std::string body;
    const Json::Value* msgs = td_cmd_messages(root);
    for (Json::ArrayIndex i = 0; msgs && i < msgs->size() && body.empty(); ++i) {
        const Json::Value* params = td_msg_params((*msgs)[i]);
        for (Json::ArrayIndex k = 0; params && k < params->size(); ++k) {
            const Json::Value& p = (*params)[k];
            if (!p.isString()) continue;
            const std::string s = p.asString();
            const size_t b = s.find_first_not_of(" \t\r\n");
            if (b != std::string::npos && s[b] == static_cast<char>(0x7B)) { body = s.substr(b); break; }
        }
    }
    return body;
}

// 发送命令并阻塞等待 CommandOutput。返回 FreeMem 管理的字符串，超时返回 nullptr。
// 命令通道要求不带前导 '/'，这里统一剥掉，调用方可以按游戏内写法传参。
static char* engine_send_cmd_wait(const std::string& raw_cmd, int timeout_ms) {
    // 去首位 '/'：实现已收敛到 py_tooldelta_shared.h。
    std::string cmd = td_strip_leading_slash(raw_cmd.c_str());
    std::string rid = td_gen_uuid_36();
    Py_BEGIN_ALLOW_THREADS
    SendWebSocketCommandNeedResponse((char*)cmd.c_str(), (char*)rid.c_str());
    Py_END_ALLOW_THREADS

    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 1);
    while (std::chrono::steady_clock::now() < deadline) {
        char* resp = NULL;
        Py_BEGIN_ALLOW_THREADS
        resp = ConsumeCommandResponseCB();
        if (!resp || !*resp) {
            if (resp) { FreeMem(resp); resp = NULL; }
            NeoWaitCommandResponse(50);
            resp = ConsumeCommandResponseCB();
        }
        Py_END_ALLOW_THREADS

        if (resp && *resp) return resp;
        if (resp) FreeMem(resp);
    }
    return nullptr;
}

static bool engine_dict_set_double(PyObject* d, const char* key, double v) {
    PyObject* o = PyFloat_FromDouble(v);
    if (!o) return false;
    const int rc = PyDict_SetItemString(d, key, o);
    Py_DECREF(o);
    return rc == 0;
}

static bool engine_dict_set_long(PyObject* d, const char* key, long v) {
    PyObject* o = PyLong_FromLong(v);
    if (!o) return false;
    const int rc = PyDict_SetItemString(d, key, o);
    Py_DECREF(o);
    return rc == 0;
}

// JSON 数值/字符串统一取 double（服务端有的版本把坐标序列化成字符串）。
static double engine_json_num(const Json::Value& v, double dflt) {
    if (v.isDouble() || v.isInt64() || v.isUInt64() || v.isInt() || v.isUInt())
        return v.asDouble();
    if (v.isString()) {
        try { return std::stod(v.asString()); } catch (...) { return dflt; }
    }
    return dflt;
}

// query_inventory(selector, timeout_ms=5000) -> dict|None
// 用 codebuilder_actorinfo inventory <selector> 查询背包。
// 数据实际在 CommandOutput.DataSet（OutputType==4）：部分服务端只填 DataSet，
// 不把它塞进 OutputMessages[*].Parameters。原实现只读 Parameters ⇒ 恒返回 None。
// 这里先看 DataSet，取不到再回退 Parameters；DataSet 可能是「JSON 字符串里再套
// 一层 JSON 字符串」，按插件 core.py 的做法最多解两层；并兼容 {"inventory":...} 包裹。
static bool engine_parse_dataset(const std::string& text, Json::Value& out) {
    std::string cur = text;
    // 去掉 UTF-8 BOM / 前后空白
    if (cur.size() >= 3 && (unsigned char)cur[0] == 0xEF &&
        (unsigned char)cur[1] == 0xBB && (unsigned char)cur[2] == 0xBF)
        cur.erase(0, 3);
    for (int depth = 0; depth < 3; ++depth) {
        const size_t b = cur.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) return false;
        if (cur[b] != static_cast<char>(0x7B) && cur[b] != static_cast<char>(0x5B)) return false;
        Json::Value parsed;
        Json::Reader reader;
        if (!reader.parse(cur, parsed)) return false;
        if (!parsed.isString()) { out = parsed; return true; }
        cur = parsed.asString();   // 再套一层字符串：继续解
    }
    return false;
}

static PyObject* engine_query_inventory(PyObject* self, PyObject* args) {
    (void)self;
    const char* selector;
    int timeout_ms = 5000;
    if (!PyArg_ParseTuple(args, "s|i", &selector, &timeout_ms)) return NULL;

    char* resp = engine_send_cmd_wait(
        std::string("codebuilder_actorinfo inventory ") + selector, timeout_ms);
    if (!resp) Py_RETURN_NONE;

    Json::Value root;
    Json::Reader reader;
    const bool ok = reader.parse(resp, root);
    FreeMem(resp);
    if (!ok) Py_RETURN_NONE;

    // SuccessCount == 0 表示查询失败（插件同样直接判失败）。
    // 用 const 引用取快照，避免 operator[] 往树里插 null 成员。
    const Json::Value& croot = root;
    if (croot.isMember("SuccessCount")) {
        const Json::Value& sc = croot["SuccessCount"];
        long long n = -1;
        if (sc.isIntegral() || sc.isUInt() || sc.isInt()) n = sc.asInt64();
        else if (sc.isString()) { try { n = std::stoll(sc.asString()); } catch (...) {} }
        if (n == 0) Py_RETURN_NONE;
    }

    Json::Value data;
    bool have = false;

    // ① 首选 DataSet（OutputType==4 的背包载荷）
    if (croot.isMember("DataSet") && croot["DataSet"].isString()) {
        const std::string ds = croot["DataSet"].asString();
        if (!ds.empty()) have = engine_parse_dataset(ds, data);
    }

    // ② 回退：OutputMessages[*].Parameters 里的 JSON 体
    if (!have) {
        const std::string body = engine_first_json_param(root);
        if (!body.empty()) {
            Json::Value parsed;
            Json::Reader r2;
            if (r2.parse(body, parsed)) { data = parsed; have = true; }
        }
    }
    if (!have) Py_RETURN_NONE;

    // 少数服务端把真正的 JSON 再包一层：{"body":"{...}"}
    if (data.isObject() && data.isMember("body") && data["body"].isString()) {
        Json::Value unwrapped;
        Json::Reader r2;
        if (r2.parse(data["body"].asString(), unwrapped)) data = unwrapped;
    }
    // 兼容 {"inventory": {...}} 包裹：插件读 payload.get("inventory", payload)。
    if (data.isObject() && data.isMember("inventory") && data["inventory"].isObject())
        data = data["inventory"];

    return EngineJsonToPy(data);
}

// get_item_count(target, item, data=-1, timeout_ms=3000) -> int|None
// 用 clear <target> <item> <data> 0 统计：maxCount=0 不会真的清掉物品，
// 但服务端仍会在 SuccessCount 里回带匹配数量（no.items 表示 0）。
static PyObject* engine_get_item_count(PyObject* self, PyObject* args) {
    (void)self;
    const char* target;
    const char* item;
    int data = -1;
    int timeout_ms = 3000;
    if (!PyArg_ParseTuple(args, "ss|ii", &target, &item, &data, &timeout_ms)) return NULL;

    const std::string cmd = std::string("clear ") + target + " " + item + " "
        + std::to_string(data) + " 0";
    char* resp = engine_send_cmd_wait(cmd, timeout_ms);
    if (!resp) Py_RETURN_NONE;

    Json::Value root;
    Json::Reader reader;
    const bool ok = reader.parse(resp, root);
    FreeMem(resp);
    if (!ok) Py_RETURN_NONE;

    const Json::Value* msgs = td_cmd_messages(root);
    for (Json::ArrayIndex i = 0; msgs && i < msgs->size(); ++i) {
        const std::string text = td_msg_text((*msgs)[i]);
        if (text.find("commands.clear.failure.no.items") != std::string::npos)
            return PyLong_FromLong(0);
    }

    // ⚠ 不能用 root["SuccessCount"]：root 是非 const 的 Json::Value，operator[] 在字段
    // **不存在**时会往树里**插入一个 null 成员**。后果两个：
    //   · 本函数可能被调多次，树里的成员数单调增长（内存慢漏）；
    //   · Json::Value 的 getMemberNames() 会因为新增键而重新排序，依赖键序的代码失效。
    // 用 const 引用取快照（不存在就是 nullValue，不会插入）。
    const Json::Value& croot = root;
    const Json::Value& sc = croot["SuccessCount"];
    if (sc.isIntegral() || sc.isUInt() || sc.isInt()) return PyLong_FromLongLong(sc.asInt64());
    if (sc.isString()) {
        try { return PyLong_FromLongLong(std::stoll(sc.asString())); } catch (...) {}
    }
    Py_RETURN_NONE;
}

// get_player_pos(target, timeout_ms=3000) -> dict|None
// querytarget 返回 {"Targets":[{"Position":{...},"yRot":..,"Dimension":..}]}；
// 字段名大小写/下划线各版本不一致，这里都兼容。
static PyObject* engine_get_player_pos(PyObject* self, PyObject* args) {
    (void)self;
    const char* target;
    int timeout_ms = 3000;
    if (!PyArg_ParseTuple(args, "s|i", &target, &timeout_ms)) return NULL;

    char* resp = engine_send_cmd_wait(std::string("querytarget ") + target, timeout_ms);
    if (!resp) Py_RETURN_NONE;

    Json::Value root;
    Json::Reader reader;
    const bool ok = reader.parse(resp, root);
    FreeMem(resp);
    if (!ok) Py_RETURN_NONE;

    const std::string body = engine_first_json_param(root);
    Json::Value data = root;
    if (!body.empty()) {
        Json::Value parsed;
        Json::Reader r2;
        if (r2.parse(body, parsed)) data = parsed;
    }
    if (!data.isObject()) Py_RETURN_NONE;

    // /querytarget 的结果在 Targets[0]，也兼容直接给对象的形式。
    const Json::Value* obj = &data;
    if (data.isMember("Targets") && data["Targets"].isArray() && data["Targets"].size() > 0)
        obj = &data["Targets"][0];
    else if (data.isMember("targets") && data["targets"].isArray() && data["targets"].size() > 0)
        obj = &data["targets"][0];
    if (!obj->isObject()) Py_RETURN_NONE;

    const Json::Value* pos = nullptr;
    const char* pos_keys[] = { "Position", "position", "pos" };
    for (const char* k : pos_keys) {
        if (obj->isMember(k) && (*obj)[k].isObject()) { pos = &(*obj)[k]; break; }
    }
    if (!pos) Py_RETURN_NONE;

    const double x = engine_json_num((*pos)["x"], 0.0);
    const double y = engine_json_num((*pos)["y"], 0.0);
    const double z = engine_json_num((*pos)["z"], 0.0);

    double y_rot = 0.0;
    const char* rot_keys[] = { "yRot", "y_rot", "yaw" };
    for (const char* k : rot_keys) {
        if (obj->isMember(k)) { y_rot = engine_json_num((*obj)[k], 0.0); break; }
        if (data.isMember(k)) { y_rot = engine_json_num(data[k], 0.0); break; }
    }

    long dimension = 0;
    const char* dim_keys[] = { "Dimension", "dimension" };
    for (const char* k : dim_keys) {
        if (obj->isMember(k)) { dimension = (long)engine_json_num((*obj)[k], 0.0); break; }
        if (data.isMember(k)) { dimension = (long)engine_json_num(data[k], 0.0); break; }
    }

    PyObject* out = PyDict_New();
    if (!out) return NULL;
    if (!engine_dict_set_double(out, "x", x) ||
        !engine_dict_set_double(out, "y", y) ||
        !engine_dict_set_double(out, "z", z) ||
        !engine_dict_set_double(out, "y_rot", y_rot) ||
        !engine_dict_set_long(out, "dimension", dimension)) {
        Py_DECREF(out);
        return NULL;
    }
    return out;
}

static PyMethodDef kQueryMethods[] = {
    {"query_inventory", engine_query_inventory, METH_VARARGS,
     "Query a player inventory via codebuilder_actorinfo. query_inventory(selector, timeout_ms=5000) -> dict|None"},
    {"get_item_count", engine_get_item_count, METH_VARARGS,
     "Count items in target's inventory. get_item_count(target, item, data=-1, timeout_ms=3000) -> int|None"},
    {"get_player_pos", engine_get_player_pos, METH_VARARGS,
     "Query a player position (needs op). get_player_pos(target, timeout_ms=3000) -> dict|None"},
    {NULL, NULL, 0, NULL}
};

int EngineRegisterQueryMethods(PyObject* module) {
    return EngineAddMethods(module, kQueryMethods);
}
