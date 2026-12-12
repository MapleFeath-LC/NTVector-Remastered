//  py_cbrelay.cpp —— 命令方块中继（原生版）。
//
//  Python 版插件（wows命令方块中转站）的做法：把命令写进一排脉冲/无条件命令方块，
// 用 CommandBlockUpdate 把 NeedsRedstone 置 false 让服务端下一 tick 执行一次，
// 等 3 刻再置回 true 并清空命令，从而绕开 140/77 包「只本地执行」与 512 字节上限。
//
//  原生版把这条链路搬进宿主，并**优先走 aiCommand**：AI 通道已经是服务端按玩家
//  执行的权威通路，能走就不必再动世界的命令方块（省 2 包 + 300ms/条）。
//  只有超长命令、AI 通道不可用（无 OP / 拿不到 BotRuntimeID）或调用方显式要求
//  force_block 时，才真正落到命令方块。
//
//  对外 API（tooldelta 模块，全部同步返回，内部已释放 GIL 等网络往返）：
//    cbrelay_set(x, y, z, count=8)      配置一排命令方块的起点与数量（count 1~64）
//    cbrelay_enable(on=True)            开关（默认开启；关掉后 cbrelay_run 直接报未启用）
//    cbrelay_build(facing=1)            铺方块列 + 常加载区（setblock command_block）
//    cbrelay_autobuild(on=True)         首次写入失败且未铺设时自动建一次
//    cbrelay_run(cmd, timeout_ms=5000, mode=0)
//         mode 0=自动（先 AI 后方块）/ 1=只用 AI / 2=只用命令方块
//         -> {"ok":0|1, "via":"ai"|"block", "elapsed_ms":float,
//             "messages":[str...], "error":str}
//    cbrelay_stats()                    -> {"configured","enabled","count","built",
//                                            "busy","ai","block","failed"}
//    cbrelay_clear()                    清空回显窗口

#define _HAS_STD_BYTE 0
#include <Python.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "py_cbrelay.h"
#include "py_tooldelta_shared.h"
#include "ClientInstance.h"
#include "CommandBlockUpdate.h"
#include "CommandRequest.h"
#include "../Core/CmdRelayText.h"
#include "NeoLib.h"
#include "Logger.h"

extern "C" void FreeMem(void* p);

namespace {

const int kMaxBlocks = 64;
const int kActiveMs = 150;      // 「保持开启」维持 3 刻
const int kGraceMs = 150;       // 复位后再等一会儿收执行回显
const int kMaxAiBytes = 1024;   // 超过这个长度不再塞 AI 通道（保守值，实测通道本身无上限）

std::mutex gCfgLock;
int gX = 0, gY = 0, gZ = 0, gCount = 0;
bool gEnabled = true;       // 与原插件一致：配置完即处于可用状态
bool gBuilt = false;        // 方块列是否已由 cbrelay_build 建好
bool gAutoBuild = false;    // 写入失败且未铺设时自动建一次（默认关：建方块会改世界）

std::mutex gSlotLock;
std::condition_variable gSlotCv;
std::vector<bool> gBusy;        // 每个命令方块是否被占用（= 并发槽）
std::atomic<int> gBusyCount{0};

std::atomic<int> gAiCount{0};
std::atomic<int> gBlockCount{0};
std::atomic<int> gFailCount{0};

// 最近一次「把机器人传到方块中心」的时间（用 aiCommand 发 tp，15 秒一次就够）
std::mutex gTpLock;
int64_t gLastTpMs = 0;

void SleepMs(int ms) {
    if (ms <= 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool AcquireSlot(int timeoutMs, int& index) {
    std::unique_lock<std::mutex> lk(gSlotLock);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeoutMs));
    while (true) {
        for (size_t i = 0; i < gBusy.size(); i++) {
            if (!gBusy[i]) {
                gBusy[i] = true;
                index = (int)i;
                gBusyCount.fetch_add(1);
                return true;
            }
        }
        if (gSlotCv.wait_until(lk, deadline) == std::cv_status::timeout) return false;
    }
}

void ReleaseSlot(int index) {
    std::lock_guard<std::mutex> lk(gSlotLock);
    if (index >= 0 && index < (int)gBusy.size()) gBusy[index] = false;
    gBusyCount.fetch_sub(1);
    gSlotCv.notify_one();
}

std::string BotName() {
    char* p = NeoGetLocalPlayerName();
    if (!p) return std::string();
    std::string s(p);
    FreeMem(p);
    return s;
}

// 还原「玩家身份」：命令方块执行时没有 @s / ~ ~ ~ / 维度上下文，
// 用 execute as <机器人> at @s 把上下文补回来（与原插件一致）。
std::string WrapForPlayer(const std::string& cmd) {
    std::string line = td_strip_leading_slash(cmd.c_str());
    if (line.empty()) return line;
    if (line.compare(0, 8, "execute ") == 0) return line;
    std::string name = BotName();
    if (name.empty()) return line;
    return std::string("execute as @a[name=\"") + name + "\"] at @s run " + line;
}

// 把机器人送到方块列中心：CommandBlockUpdate 要求方块在「已加载且够得着」的范围内，
// 和原插件一样 15 秒补一次，避免机器人跑远后写入被服务端丢弃。
void EnsureNear(int bx, int by, int bz) {
    int64_t now = CmdRelayText::NowMs();
    {
        std::lock_guard<std::mutex> lk(gTpLock);
        if (now - gLastTpMs < 15000) return;
        gLastTpMs = now;
    }
    char buf[96];
    snprintf(buf, sizeof(buf), "tp %d %d %d", bx + gCount / 2, by, bz);
    if (!td_ai_cmd_route(buf, NULL)) {
        std::lock_guard<std::mutex> lk(gTpLock);
        gLastTpMs = 0;   // 通道不可用，别把时间戳占住
    }
}

// 通用服务端命令投递：aiCommand 先行；不可用时退 CommandRequest(77)
// （走方块建设的 setblock / tickingarea 都是短命令，77 的 512 字节上限够用）。
bool SendServerCommand(const std::string& cmd) {
    if (td_ai_cmd_route(cmd, NULL)) return true;
    std::shared_ptr<ConnectInstance> inst = g_connection_snapshot();
    if (!inst) return false;
    CommandRequest req{};
    req.RandomUUID = td_gen_uuid_16();
    req.command = cmd;
    int rc = 0;
    Py_BEGIN_ALLOW_THREADS
    rc = inst->WritePacket(req);
    Py_END_ALLOW_THREADS
    return rc == 0;
}

bool WriteBlock(int x, int y, int z, const std::string& cmd, bool active) {
    std::shared_ptr<ConnectInstance> inst = g_connection_snapshot();
    if (!inst) return false;
    CommandBlockUpdate pkt{};
    pkt.Block = true;
    pkt.Position = BlockPos{x, y, z};
    pkt.Mode = CommandBlockModeImpulse;
    pkt.NeedsRedstone = !active;      // active=true ⇒ 保持开启 ⇒ 服务端下一 tick 执行一次
    pkt.Conditional = false;
    pkt.Command = cmd;
    pkt.LastOutput = "";
    pkt.Name = "";
    pkt.ShouldTrackOutput = false;
    pkt.TickDelay = 0;
    pkt.ExecuteOnFirstTick = true;
    int rc = 0;
    Py_BEGIN_ALLOW_THREADS
    rc = inst->WritePacket(pkt);
    Py_END_ALLOW_THREADS
    return rc == 0;
}

// 铺设整条方块列 + 常加载区。cbrelay_build 与「自动补建」共用这一份实现。
struct BuildStats {
    int built = 0;
    int failed = 0;
    bool tickingArea = false;
};

BuildStats BuildStrip(int facing) {
    BuildStats st;
    int sx = 0, sy = 0, sz = 0, count = 0;
    {
        std::lock_guard<std::mutex> lk(gCfgLock);
        sx = gX; sy = gY; sz = gZ; count = gCount;
    }
    if (count <= 0) return st;
    if (facing < 0 || facing > 5) facing = 1;   // 0..5 = 命令方块的六面朝向

    for (int i = 0; i < count; i++) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "setblock %d %d %d command_block [\"facing_direction\"=%d]",
                 sx + i, sy, sz, facing);
        if (SendServerCommand(buf)) st.built++;
        else st.failed++;
        // 每块之间隔 20ms，避免同 tick 连发被服务端按区块合并丢弃。
        // BuildStrip 既可能由 Python 线程同步调用（必须先放 GIL，否则 N×20ms
        // 里整个解释器停摆），也可能由原生自动补建线程调用（无 GIL，直接用
        // PyEval_SaveThread 会断言），所以按当前状态二选一。
        if (PyGILState_Check()) {
            Py_BEGIN_ALLOW_THREADS
            SleepMs(20);
            Py_END_ALLOW_THREADS
        } else {
            SleepMs(20);
        }
    }

    // 常加载区包住整条方块列：方块离开加载范围后 CommandBlockUpdate 会被服务端忽略。
    // 失败不算致命（服里可能禁用了 tickingarea），只记 warn。
    SendServerCommand("tickingarea remove cbrelay_strip");
    char ta[192];
    snprintf(ta, sizeof(ta), "tickingarea add %d %d %d %d %d %d cbrelay_strip",
             sx, sy, sz, sx + count - 1, sy, sz);
    st.tickingArea = SendServerCommand(ta);
    if (!st.tickingArea) LOG(LOG_WARN, "[cbrelay] 常加载区添加失败（setblock 仍已完成）");

    {
        std::lock_guard<std::mutex> lk(gCfgLock);
        gBuilt = (st.failed == 0);
    }
    {
        std::lock_guard<std::mutex> lk(gTpLock);
        gLastTpMs = 0;
    }
    return st;
}

PyObject* MakeResult(bool ok, const char* via, double elapsedMs,
                     const std::vector<std::string>& messages, const std::string& error) {
    PyObject* d = PyDict_New();
    if (!d) return NULL;
    PyObject* v = PyLong_FromLong(ok ? 1 : 0);
    PyDict_SetItemString(d, "ok", v); Py_DECREF(v);
    v = PyUnicode_FromString(via ? via : "");
    PyDict_SetItemString(d, "via", v); Py_DECREF(v);
    v = PyFloat_FromDouble(elapsedMs);
    PyDict_SetItemString(d, "elapsed_ms", v); Py_DECREF(v);
    PyObject* arr = PyList_New(0);
    for (const auto& m : messages) {
        PyObject* s = PyUnicode_FromString(m.c_str());
        if (s) { PyList_Append(arr, s); Py_DECREF(s); }
    }
    PyDict_SetItemString(d, "messages", arr); Py_DECREF(arr);
    v = PyUnicode_FromString(error.c_str());
    PyDict_SetItemString(d, "error", v); Py_DECREF(v);
    return d;
}

PyObject* cbrelay_set(PyObject*, PyObject* args) {
    int x = 0, y = 0, z = 0, count = 8;
    if (!PyArg_ParseTuple(args, "iii|i", &x, &y, &z, &count)) return NULL;
    count = std::max(1, std::min(kMaxBlocks, count));
    {
        std::lock_guard<std::mutex> lk(gCfgLock);
        gX = x; gY = y; gZ = z; gCount = count;
        gBuilt = false;   // 换了坐标就等于没铺过
    }
    {
        std::lock_guard<std::mutex> lk(gSlotLock);
        gBusy.assign((size_t)count, false);
    }
    {
        std::lock_guard<std::mutex> lk(gTpLock);
        gLastTpMs = 0;
    }
    LOG(LOG_INFO, "[cbrelay] 配置中转站 (", x, ",", y, ",", z, ") 方块数 ", count);
    Py_RETURN_NONE;
}

PyObject* cbrelay_enable(PyObject*, PyObject* args) {
    int on = 1;
    if (!PyArg_ParseTuple(args, "|p", &on)) return NULL;
    bool prev = gEnabled;
    gEnabled = on != 0;
    PyObject* r = PyBool_FromLong(prev ? 1 : 0);
    return r;
}

PyObject* cbrelay_build(PyObject*, PyObject* args) {
    int facing = 1;
    if (!PyArg_ParseTuple(args, "|i", &facing)) return NULL;
    {
        std::lock_guard<std::mutex> lk(gCfgLock);
        if (gCount <= 0)
            return MakeResult(false, "build", 0.0, {}, "未配置命令方块坐标（先 cbrelay_set）");
    }
    int64_t t0 = CmdRelayText::NowMs();
    BuildStats st = BuildStrip(facing);
    bool okAll = (st.failed == 0);

    PyObject* d = PyDict_New();
    if (!d) return NULL;
    PyObject* v;
    v = PyBool_FromLong(okAll ? 1 : 0); PyDict_SetItemString(d, "ok", v); Py_DECREF(v);
    v = PyLong_FromLong(st.built); PyDict_SetItemString(d, "built", v); Py_DECREF(v);
    v = PyLong_FromLong(st.failed); PyDict_SetItemString(d, "failed", v); Py_DECREF(v);
    v = PyBool_FromLong(st.tickingArea ? 1 : 0); PyDict_SetItemString(d, "tickingarea", v); Py_DECREF(v);
    v = PyFloat_FromDouble((double)(CmdRelayText::NowMs() - t0));
    PyDict_SetItemString(d, "elapsed_ms", v); Py_DECREF(v);
    v = PyUnicode_FromString(okAll ? "" : "部分方块写入失败（多半是位置被占用/越界/无权限）");
    PyDict_SetItemString(d, "error", v); Py_DECREF(v);
    LOG(LOG_INFO, "[cbrelay] 建设方块列 ", st.built, "/", st.built + st.failed,
        "，常加载区 ", st.tickingArea ? "OK" : "失败");
    return d;
}

PyObject* cbrelay_stats(PyObject*, PyObject*) {
    int count = 0, busy = 0;
    bool built = false;
    {
        std::lock_guard<std::mutex> lk(gCfgLock);
        count = gCount;
        built = gBuilt;
    }
    busy = gBusyCount.load();
    PyObject* d = PyDict_New();
    if (!d) return NULL;
    PyObject* v;
    v = PyBool_FromLong(count > 0 ? 1 : 0); PyDict_SetItemString(d, "configured", v); Py_DECREF(v);
    v = PyBool_FromLong(gEnabled ? 1 : 0); PyDict_SetItemString(d, "enabled", v); Py_DECREF(v);
    v = PyLong_FromLong(count); PyDict_SetItemString(d, "count", v); Py_DECREF(v);
    v = PyBool_FromLong(built ? 1 : 0); PyDict_SetItemString(d, "built", v); Py_DECREF(v);
    v = PyLong_FromLong(busy); PyDict_SetItemString(d, "busy", v); Py_DECREF(v);
    v = PyLong_FromLong(gAiCount.load()); PyDict_SetItemString(d, "ai", v); Py_DECREF(v);
    v = PyLong_FromLong(gBlockCount.load()); PyDict_SetItemString(d, "block", v); Py_DECREF(v);
    v = PyLong_FromLong(gFailCount.load()); PyDict_SetItemString(d, "failed", v); Py_DECREF(v);
    return d;
}

PyObject* cbrelay_clear(PyObject*, PyObject*) {
    CmdRelayText::Clear();
    Py_RETURN_NONE;
}

PyObject* cbrelay_run(PyObject*, PyObject* args) {
    char* cmd = NULL;
    int timeoutMs = 5000;
    int mode = 0;
    if (!PyArg_ParseTuple(args, "s|ii", &cmd, &timeoutMs, &mode)) return NULL;
    const std::string line(cmd ? cmd : "");
    if (line.empty()) return MakeResult(false, "", 0.0, {}, "空命令");
    if (!gEnabled) return MakeResult(false, "", 0.0, {}, "中继未启用（先 cbrelay_enable(True)）");

    int64_t t0 = CmdRelayText::NowMs();

    // ① 优先 aiCommand：服务端按玩家执行，没有命令方块开销，也不受 512 字节包限制的
    //    协议层约束（仍受服务端命令文本上限，故超长还是走方块）。
    const bool aiAllowed = (mode != 2);
    const bool aiForce = (mode == 1);
    if (aiAllowed && line.size() <= (size_t)kMaxAiBytes && td_ai_cmd_route_ready()) {
        if (td_ai_cmd_route(line, NULL)) {
            gAiCount.fetch_add(1);
            std::vector<std::string> msgs;
            CmdRelayText::TakeSince(t0, 8, msgs);
            return MakeResult(true, "ai", (double)(CmdRelayText::NowMs() - t0), msgs, "");
        }
    } else if (aiForce) {
        return MakeResult(false, "ai", (double)(CmdRelayText::NowMs() - t0), {},
                          "AI 通道不可用（无连接/取不到 BotRuntimeID）");
    }

    // ② 落到命令方块
    int sx = 0, sy = 0, sz = 0, count = 0;
    {
        std::lock_guard<std::mutex> lk(gCfgLock);
        sx = gX; sy = gY; sz = gZ; count = gCount;
    }
    if (count <= 0) {
        gFailCount.fetch_add(1);
        return MakeResult(false, "block", 0.0, {}, "未配置命令方块坐标（先 cbrelay_set）");
    }

    int slot = -1;
    bool gotSlot = false;
    // 等空格最长 timeoutMs（默认 5s）：持 GIL 等会把解释器一起停摆，先放掉。
    // cbrelay_run 只从 Python 调用，故直接释放即可。
    Py_BEGIN_ALLOW_THREADS
    gotSlot = AcquireSlot(timeoutMs, slot);
    Py_END_ALLOW_THREADS
    if (!gotSlot || slot >= count) {
        if (slot >= 0) ReleaseSlot(slot);
        gFailCount.fetch_add(1);
        return MakeResult(false, "block", (double)(CmdRelayText::NowMs() - t0), {},
                          "排队超时（命令方块全忙）");
    }

    const int bx = sx + slot, by = sy, bz = sz;
    const std::string wrapped = WrapForPlayer(line);
    const int64_t startMs = CmdRelayText::NowMs();
    bool ok = false;
    std::string err;
    EnsureNear(sx, sy, sz);
    // 写命令 + 保持开启（服务端下一 tick 执行一次）
    bool wrote = WriteBlock(bx, by, bz, wrapped, true);
    if (!wrote) {
        bool built = false, autoBuild = false;
        {
            std::lock_guard<std::mutex> lk(gCfgLock);
            built = gBuilt;
            autoBuild = gAutoBuild;
        }
        // 没铺过方块列、且开了自动补建：铺一次再重试（只做一次，避免反复改世界）
        if (!built && autoBuild) {
            LOG(LOG_INFO, "[cbrelay] 首次写入失败，自动铺设方块列");
            BuildStrip(1);
            wrote = WriteBlock(bx, by, bz, wrapped, true);
        }
        if (!wrote) {
            err = built ? "写入命令方块失败（连接不可用或背压）"
                        : "写入命令方块失败：方块列可能还没铺（先 cbrelay_build）";
        }
    }
    if (wrote) {
        // 保持开启 3 刻 + 收执行回显的等待（各 150ms）。cbrelay_run 只从 Python 调用，
        // 持 GIL 睡会把解释器一起停摆，这里直接放掉。
        Py_BEGIN_ALLOW_THREADS
        SleepMs(kActiveMs);
        SleepMs(kGraceMs);
        Py_END_ALLOW_THREADS
        if (!WriteBlock(bx, by, bz, "", false)) {
            // 复位失败不算命令失败：命令已经执行过，只是方块停在「保持开启」，
            // 下一轮只是再执行一次空命令，无副作用。
            LOG(LOG_WARN, "[cbrelay] 复位命令方块失败 (", bx, ",", by, ",", bz, ")");
        }
        ok = true;
        gBlockCount.fetch_add(1);
    }
    ReleaseSlot(slot);

    std::vector<std::string> msgs;
    CmdRelayText::TakeSince(startMs, 8, msgs);
    if (!ok) gFailCount.fetch_add(1);
    double elapsed = (double)(CmdRelayText::NowMs() - t0);
    return MakeResult(ok, "block", elapsed, msgs, ok ? "" : err);
}

PyObject* cbrelay_autobuild(PyObject*, PyObject* args) {
    int on = 1;
    if (!PyArg_ParseTuple(args, "|p", &on)) return NULL;
    bool prev;
    {
        std::lock_guard<std::mutex> lk(gCfgLock);
        prev = gAutoBuild;
        gAutoBuild = on != 0;
    }
    return PyBool_FromLong(prev ? 1 : 0);
}

PyMethodDef cbrelay_methods[] = {
    {"cbrelay_set",    cbrelay_set,    METH_VARARGS, "cbrelay_set(x, y, z, count=8)：配置命令方块中继站"},
    {"cbrelay_enable", cbrelay_enable, METH_VARARGS, "cbrelay_enable(on=True) -> 之前的开关状态"},
    {"cbrelay_run",    cbrelay_run,    METH_VARARGS,
     "cbrelay_run(cmd, timeout_ms=5000, mode=0) -> {ok, via, elapsed_ms, messages, error}；"
     "mode 0=自动（先 aiCommand 后命令方块）/1=只走 AI/2=只走命令方块"},
    {"cbrelay_build",  cbrelay_build,  METH_VARARGS,
     "cbrelay_build(facing=1) -> {ok, built, failed, tickingarea, elapsed_ms, error}；"
     "铺一排命令方块并加常加载区"},
    {"cbrelay_stats",  cbrelay_stats,  METH_NOARGS,  "cbrelay_stats() -> 计数与状态"},
    {"cbrelay_autobuild", cbrelay_autobuild, METH_VARARGS,
     "cbrelay_autobuild(on=True) -> 旧值；首次写入失败且未铺设时自动建一次方块列"},
    {"cbrelay_clear",  cbrelay_clear,  METH_NOARGS,  "cbrelay_clear()：清空回显窗口"},
    {NULL, NULL, 0, NULL},
};

}  // namespace

extern "C" PyMethodDef* get_td_cbrelay_methods(void) {
    return cbrelay_methods;
}
