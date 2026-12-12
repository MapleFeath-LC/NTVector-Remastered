// engine_movement.cpp —— engine 模块的移动 / 视角 / 按键模拟接口，从 engine.cpp 拆出。
#include <Python.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "ClientInstance.h"
#include "ConnectInstance.h"
#include "ErrorPython.h"
#include "LocalPlayer.h"
#include "Logger.h"
#include "MovePlayer.h"
#include "Py3Compat.h"
#include "StartupParams.h"
#include "engine_internal.h"
#include "engine_module_parts.h"

// 发送 MovePlayer 旋转包 (1.21.120, mode=3 rotation)，让服务器直接应用视角变化。
// 取值统一走 LocalPlayerSnapshot：与 get_head_* 用的是同一份服务器确认状态。
static void sendHeadRotationPacket(ClientInstance* ci, const LocalPlayerSnapshot& player) {
    MovePlayer mp;
    mp.EntityRuntimeID = player.entityRuntimeID;
    mp.Position = player.position;
    mp.Pitch = player.headRotation.x;   // 俯仰角
    mp.Yaw = player.headRotation.y;     // 偏转角
    mp.HeadYaw = player.headYaw;
    mp.Mode = 3;                     // rotation
    // （= 改造前逐字节相同），Params::pos_gravity 打开后改用服务端下发的真实落地状态，
    // 由服务端自己决定要不要把机器人拉下去。player 取自 lp->GetSnapshot()。
    mp.OnGround = Params::pos_gravity ? player.onGround : true;
    mp.RiddenRuntimeID = 0;
    mp.Tick = (__int64)ci->getTick();
    // 判空：disconnect 后 getInstance() 返回 nullptr，解引用会直接崩。
    // 这是插件每 tick 可能调用的路径，断线瞬间必然命中。
    std::shared_ptr<ConnectInstance> conn = ci->getInstanceShared();
    if (!conn) return;
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    Py_BEGIN_ALLOW_THREADS
    conn->WritePacket(mp);
    Py_END_ALLOW_THREADS
}
static PyObject* add_head_x(PyObject* self, PyObject* args) {
    float input_num;
    if (!PyArg_ParseTuple(args, "f", &input_num)) {
        return NULL;
    }
    // add_head_x = 俯仰角 pitch（上下），对应 headRotation.x
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    // 租约：本函数在 WritePacket 处释放 GIL（Py_BEGIN_ALLOW_THREADS），那段时间另一个
    // Python 线程可以跑完 engine.disconnect()；没有租约，返回后的 ci->/lp-> 就是对
    // 已析构对象解引用。持租约期间对象不会被析构，最后一个归还者才执行 delete。
    ClientInstance::Lease lease = ci->acquireLease();
    if (!lease) { SetNotReadyError(); return NULL; }
    LocalPlayer* lp = ci->getLocalPlayer();
    // AddHeadRotation 累加到 headRotation.x（yaw 参数传 0 故 headYaw 不变），
    // 并把旋转标记为「尚未被服务器确认」，等回包后再校正。
    lp->AddHeadRotation(input_num, 0);
    sendHeadRotationPacket(ci, lp->GetSnapshot());
    ci->updateLocalPlayerStateOnServer();
    Py_RETURN_NONE;
}
static PyObject* add_head_y(PyObject* self, PyObject* args) {
    float input_num;
    if (!PyArg_ParseTuple(args, "f", &input_num)) {
        return NULL;
    }
    // add_head_y = 偏转角 yaw（左右），对应 headRotation.y；headYaw 跟随身体水平旋转
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    // 租约：本函数在 WritePacket 处释放 GIL（Py_BEGIN_ALLOW_THREADS），那段时间另一个
    // Python 线程可以跑完 engine.disconnect()；没有租约，返回后的 ci->/lp-> 就是对
    // 已析构对象解引用。持租约期间对象不会被析构，最后一个归还者才执行 delete。
    ClientInstance::Lease lease = ci->acquireLease();
    if (!lease) { SetNotReadyError(); return NULL; }
    LocalPlayer* lp = ci->getLocalPlayer();
    // AddHeadRotation(0, yaw) 同时累加 headRotation.y 与 headYaw，并标记未确认
    lp->AddHeadRotation(0, input_num);
    sendHeadRotationPacket(ci, lp->GetSnapshot());
    ci->updateLocalPlayerStateOnServer();
    Py_RETURN_NONE;
}
static PyObject* get_head_x(PyObject* self, PyObject* args) {
    // get_head_x = 俯仰角 pitch
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    const LocalPlayerSnapshot state = ci->getLocalPlayer()->GetSnapshot();
    // 未获得服务器确认的旋转时返回 None（此时读到的只是 0/陈旧值）
    if (!state.rotationAvailable) Py_RETURN_NONE;
    return PyFloat_FromDouble(state.headRotation.x);
}
static PyObject* get_head_y(PyObject* self, PyObject* args) {
    // get_head_y = 偏转角 yaw
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    const LocalPlayerSnapshot state = ci->getLocalPlayer()->GetSnapshot();
    if (!state.rotationAvailable) Py_RETURN_NONE;
    return PyFloat_FromDouble(state.headRotation.y);
}
// ---- 坐标写入（A2）----------------------------------------------------------
// 一次调用只写一次、只推一次包。旧三件套各自独立推送，斜向位移会被拆成两个出站包，
// 服务端看到的是一条 L 形折线（反作弊最容易标记的形态之一）。
static PyObject* add_pot_apply(float dx, float dy, float dz) {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    // AddPosition 一次累加三轴，并标记「尚未被服务器确认」
    ci->getLocalPlayer()->AddPosition(dx, dy, dz);
    ci->updateLocalPlayerStateOnServer();   // 只推这一帧（B6：心跳开=已入队，心跳关=已同步发出）
    Py_RETURN_NONE;
}
static PyObject* add_pot(PyObject* self, PyObject* args) {
    float dx, dy, dz;
    if (!PyArg_ParseTuple(args, "fff", &dx, &dy, &dz)) {
        return NULL;
    }
    return add_pot_apply(dx, dy, dz);
}
static PyObject* add_pot_x(PyObject* self, PyObject* args) {
    float input_num;
    if (!PyArg_ParseTuple(args, "f", &input_num)) {
        return NULL;
    }
    return add_pot_apply(input_num, 0.0f, 0.0f);   // 兼容入口：内部转调 add_pot
}
static PyObject* add_pot_y(PyObject* self, PyObject* args) {
    float input_num;
    if (!PyArg_ParseTuple(args, "f", &input_num)) {
        return NULL;
    }
    return add_pot_apply(0.0f, input_num, 0.0f);
}
static PyObject* add_pot_z(PyObject* self, PyObject* args) {
    float input_num;
    if (!PyArg_ParseTuple(args, "f", &input_num)) {
        return NULL;
    }
    return add_pot_apply(0.0f, 0.0f, input_num);
}
// 绝对设置（A2）：与 add_pot 同样「一次写 + 一次推」。
// serverConfirmed=false：这是本地预测坐标，等服务器回 onIDMovePlayer 才变成确认值。
static PyObject* set_pot(PyObject* self, PyObject* args) {
    float x, y, z;
    if (!PyArg_ParseTuple(args, "fff", &x, &y, &z)) {
        return NULL;
    }
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    ci->getLocalPlayer()->SetPosition(Vec3{ x, y, z }, false);
    ci->updateLocalPlayerStateOnServer();
    Py_RETURN_NONE;
}
static PyObject* get_pot_x(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    const LocalPlayerSnapshot state = ci->getLocalPlayer()->GetSnapshot();
    // 未获得服务器确认的位置时返回 None（此时读到的只是 0/陈旧值）
    // ⚠ 本地预测值请用 get_pot_local()：本函数始终只回答「服务端确认过」的坐标。
    if (!state.positionAvailable) Py_RETURN_NONE;
    return PyFloat_FromDouble(state.position.x);
}
static PyObject* get_pot_y(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    const LocalPlayerSnapshot state = ci->getLocalPlayer()->GetSnapshot();
    if (!state.positionAvailable) Py_RETURN_NONE;
    return PyFloat_FromDouble(state.position.y);
}
static PyObject* get_pot_z(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    const LocalPlayerSnapshot state = ci->getLocalPlayer()->GetSnapshot();
    if (!state.positionAvailable) Py_RETURN_NONE;
    return PyFloat_FromDouble(state.position.z);
}
// 本地预测坐标（A1）——**不过滤** positionAvailable，写后读始终可用。
static PyObject* get_pot_local(PyObject* self, PyObject* args) {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    const LocalPlayerSnapshot state = ci->getLocalPlayer()->GetSnapshot();
    if (!state.available) Py_RETURN_NONE;
    return Py_BuildValue("(dddO)", (double)state.position.x, (double)state.position.y,
                         (double)state.position.z,
                         state.positionAvailable ? Py_True : Py_False);
}
static PyObject* move(PyObject* self, PyObject* args) {
    float x;
    float y;
    float z;
    if (!PyArg_ParseTuple(args, "fff", &x, &y, &z)) {
        return NULL;
    }
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) { SetNotReadyError(); return NULL; }
    // 租约：本函数在 WritePacket 处释放 GIL（Py_BEGIN_ALLOW_THREADS），那段时间另一个
    // Python 线程可以跑完 engine.disconnect()；没有租约，返回后的 ci->/lp-> 就是对
    // 已析构对象解引用。持租约期间对象不会被析构，最后一个归还者才执行 delete。
    ClientInstance::Lease lease = ci->acquireLease();
    if (!lease) { SetNotReadyError(); return NULL; }
    LocalPlayer* lp = ci->getLocalPlayer();
    const LocalPlayerSnapshot player = lp->GetSnapshot();
    // 1. 发送 MovePlayer 传送包 (1.21.120, mode=2 teleport)，不依赖 /tp 指令权限
    MovePlayer mp;
    mp.EntityRuntimeID = player.entityRuntimeID;
    mp.Position = Vec3{ x, y, z };
    mp.Pitch = player.headRotation.x;   // 保持当前视角
    mp.Yaw = player.headRotation.y;
    mp.HeadYaw = player.headYaw;
    mp.Mode = 2;                     // teleport
    // （= 改造前逐字节相同），Params::pos_gravity 打开后改用服务端下发的真实落地状态，
    // 由服务端自己决定要不要把机器人拉下去。player 取自 lp->GetSnapshot()。
    mp.OnGround = Params::pos_gravity ? player.onGround : true;
    mp.RiddenRuntimeID = 0;
    mp.Cause = 3;                    // command
    mp.SourceEntityType = 0;
    mp.Tick = (__int64)ci->getTick();
    // 判空：disconnect 后 getInstance() 返回 nullptr（见上）
    std::shared_ptr<ConnectInstance> conn = ci->getInstanceShared();
    if (!conn) {
        SetNotReadyError();
        return NULL;
    }
    // 释放 GIL：投递可能因高水位背压等待，持有 GIL 会冻结所有 Python 线程（含事件回调）
    Py_BEGIN_ALLOW_THREADS
    conn->WritePacket(mp);
    Py_END_ALLOW_THREADS
    // 2. 同步本地坐标。serverConfirmed=false：该坐标属于本地预测，尚未被服务器确认。
    //    ⇒ get_pot_local() 立即反映目标位置；get_pot_x/y/z 仍只在服务端确认后才返回值
    //      （旧注释写「让 get_pot 立即反映」与 SetPosition(...,false) 的实际行为矛盾）。
    lp->SetPosition(Vec3{ x, y, z }, false);
    ci->updateLocalPlayerStateOnServer();
    Py_RETURN_NONE;
}

// 按键模拟 key_down(key) / key_up(key) —— 增删 LocalPlayer::inputData 里的
// 只改状态位、不做 tick 同步：要「按下再松开」必须让出至少一个 tick（见 key_press）。
static const struct { const char* name; PlayerAuthInputData flag; } kEngineKeyMap[] = {
    {"jump",          START_JUMPING},
    {"start_jumping", START_JUMPING},
    {"jumping",       JUMPING},
    {"jump_down",     JUMP_DOWN},
    {"sneak",         SNEAKING},
    {"sneaking",      SNEAKING},
    {"start_sneaking",START_SNEAKING},
    {"sneak_down",    SNEAK_DOWN},
    {"stop_sneaking", STOP_SNEAKING},
    {"sprint",        SPRINTING},
    {"sprinting",     SPRINTING},
    {"start_sprinting", START_SPRINTING},
    {"sprint_down",   SPRINT_DOWN},
    {"stop_sprinting",STOP_SPRINTING},
    {"swim",          START_SWIMMING},
    {"start_swimming",START_SWIMMING},
    {"stop_swimming", STOP_SWIMMING},
    {"up",            UP},
    {"forward",       UP},
    {"down",          DOWN},
    {"back",          DOWN},
    {"left",          LEFT},
    {"right",         RIGHT},
    {"up_left",       UP_LEFT},
    {"up_right",      UP_RIGHT},
    {"ascend",        ASCEND},
    {"space",         ASCEND},
    {"descend",       DESCEND},
    {"shift",         DESCEND},
};

// 把单个 key（按键名 / PlayerAuthInputData 整数）解析为要操作的位。
// 失败时设置异常并返回 false（参数错一律 ValueError / TypeError，见 B3）。
static bool ResolveKeyFlags(PyObject* key_obj, std::vector<PlayerAuthInputData>& out) {
    if (PyLong_Check(key_obj)) {
        const long v = (long)PyLong_AsLong(key_obj);
        if (PyErr_Occurred()) return false;
        if (v < 0 || v > (long)PERFORM_ITEM_STACK_REQUEST) {
            PyErr_SetString(PyExc_ValueError,
                            "PlayerAuthInputData int out of range (0..36)");
            return false;
        }
        out.push_back((PlayerAuthInputData)v);
        return true;
    }
    if (PyUnicode_Check(key_obj)) {
        const char* key_name = PyUnicode_AsUTF8(key_obj);
        if (!key_name) return false;
        std::string lower;
        lower.reserve(16);
        for (const char* p = key_name; *p; ++p)
            lower.push_back((char)std::tolower((unsigned char)*p));
        for (const auto& e : kEngineKeyMap) {
            if (lower == e.name) {
                out.push_back(e.flag);
                return true;
            }
        }
        PyErr_SetString(PyExc_ValueError,
                        "unknown key: 'jump','jump_down','jumping','sneak','sneak_down',"
                        "'sneaking','start_sneaking','stop_sneaking','sprint','sprint_down',"
                        "'sprinting','start_sprinting','stop_sprinting','swim',"
                        "'start_swimming','stop_swimming','up','down','left','right',"
                        "'up_left','up_right','ascend','descend' (or a PlayerAuthInputData int)");
        return false;
    }
    PyErr_SetString(PyExc_TypeError,
                    "key must be str (key name) or int (PlayerAuthInputData)");
    return false;
}

// 解析整个 key 参数：单个 str/int，或它们的 list（key_down(['jumping','jump_down'])）。
// 失败返回 false 并已设置异常；空 list 也按参数错处理。
static bool ParseKeyFlags(PyObject* key_obj, std::vector<PlayerAuthInputData>& out) {
    if (PyUnicode_Check(key_obj) || PyLong_Check(key_obj)) {
        return ResolveKeyFlags(key_obj, out);
    }
    PyObject* seq = PySequence_Fast(
        key_obj, "key must be a key name, a PlayerAuthInputData int, or a list of them");
    if (!seq) return false;
    const Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
    for (Py_ssize_t i = 0; i < n; ++i) {
        if (!ResolveKeyFlags(PySequence_Fast_GET_ITEM(seq, i), out)) {
            Py_DECREF(seq);
            return false;
        }
    }
    Py_DECREF(seq);
    if (out.empty()) {
        PyErr_SetString(PyExc_ValueError, "key list must not be empty");
        return false;
    }
    return true;
}

// A3：心跳未开时 key_* 只改本地状态位、不会被任何发包路径读出（静默无效）。
static void warnIfHeartbeatOff(ClientInstance* ci) {
    if (!ci) return;
    static std::atomic<bool> warnedWhileOff{ false };
    if (ci->GetSourceAuthInput()) {
        warnedWhileOff.store(false, std::memory_order_relaxed);   // 已开启：重置，允许下次再提醒
        return;
    }
    if (warnedWhileOff.exchange(true, std::memory_order_relaxed)) return;   // 本区间已提醒过
    LOG(LOG_WARN, "[key] auth input heartbeat is OFF: pressed bits stay in "
        "LocalPlayer::inputData and are never sent. Call engine.enable_auth_input() "
        "(or start with --auto_auth_input).");
}

// B3/B4：按键类接口的「未就绪」与其它发包接口一致——抛异常，不用返回值表示。
// 返回 nullptr 表示异常已设置，调用方直接返回 NULL。
static LocalPlayer* require_local_player() {
    ClientInstance* ci = g_client_instance;
    if (!ci || !ci->getLocalPlayer()) {
        SetNotReadyError();
        return nullptr;
    }
    return ci->getLocalPlayer();
}

static PyObject* engine_key_set(PyObject* self, PyObject* args, bool down) {
    (void)self;
    PyObject* key_obj = NULL;
    if (!PyArg_ParseTuple(args, "O", &key_obj)) return NULL;

    std::vector<PlayerAuthInputData> flags;
    if (!ParseKeyFlags(key_obj, flags)) return NULL;

    ClientInstance* ci = g_client_instance;
    LocalPlayer* lp = require_local_player();
    if (!lp) return NULL;
    warnIfHeartbeatOff(ci);
    // ⚠ 一律走带锁的整组入口：inputData 同时被网络接收线程 push_back（见 CallbackManager），
    //   tick 线程还会 snapshotInput() 整表拷贝。直接 push_back/erase 触发重分配时，
    //   读方手里的数据指针立刻失效（use-after-free）。
    if (down) {
        lp->addInputs(flags);
    } else {
        lp->removeInputs(flags);   // 不在表中时是空操作
    }
    // B3：无返回值接口一律 None（不再 True/False —— `if not key_down(...)` 会把成功判失败）
    Py_RETURN_NONE;
}

static PyObject* engine_key_down(PyObject* self, PyObject* args) {
    return engine_key_set(self, args, true);
}

static PyObject* engine_key_up(PyObject* self, PyObject* args) {
    return engine_key_set(self, args, false);
}

// B1：语义化按键 —— 一次调用补齐服务端认的**整组位**，保持 hold_ms 后自动松开。
// ⚠ STOP_* 是**一次性**位：inputData 会被每 tick 拷贝发送，留着会无限重复，
static void ExpandPressGroup(PlayerAuthInputData flag,
                             std::vector<PlayerAuthInputData>& press,
                             std::vector<PlayerAuthInputData>& release) {
    auto push = [](std::vector<PlayerAuthInputData>& v, PlayerAuthInputData f) {
        if (std::find(v.begin(), v.end(), f) == v.end()) v.push_back(f);
    };
    switch (flag) {
    case START_JUMPING:
    case JUMPING:
    case JUMP_DOWN:
        push(press, JUMPING);
        push(press, JUMP_DOWN);
        break;
    case START_SNEAKING:
    case SNEAKING:
    case SNEAK_DOWN:
        push(press, START_SNEAKING);
        push(press, SNEAKING);
        push(press, SNEAK_DOWN);
        push(release, STOP_SNEAKING);
        break;
    case START_SPRINTING:
    case SPRINTING:
    case SPRINT_DOWN:
        push(press, START_SPRINTING);
        push(press, SPRINTING);
        push(press, SPRINT_DOWN);
        push(release, STOP_SPRINTING);
        break;
    case START_SWIMMING:
        push(press, START_SWIMMING);
        push(release, STOP_SWIMMING);
        break;
    default:
        push(press, flag);
        break;
    }
}

static PyObject* engine_key_press(PyObject* self, PyObject* args) {
    (void)self;
    PyObject* key_obj = NULL;
    int holdMs = TickTiming::kOneShotTicks * TickTiming::kTickMs;   // 默认 4 tick = 200ms
    if (!PyArg_ParseTuple(args, "O|i", &key_obj, &holdMs)) return NULL;

    std::vector<PlayerAuthInputData> keys;
    if (!ParseKeyFlags(key_obj, keys)) return NULL;
    std::vector<PlayerAuthInputData> press, release;
    for (const PlayerAuthInputData f : keys) ExpandPressGroup(f, press, release);

    if (holdMs < TickTiming::kTickMs) holdMs = TickTiming::kTickMs;   // 至少一个 tick 才会被采样

    ClientInstance* ci = g_client_instance;
    LocalPlayer* lp = require_local_player();
    if (!lp) return NULL;
    warnIfHeartbeatOff(ci);
    lp->addInputs(press);

    // 按 tick 计数等：持租约（等待期间对象可能退役），释放 GIL 让其它 Python 线程继续。
    {
        ClientInstance::Lease lease = g_client_acquire();
        if (lease) {
            const int needTicks = (holdMs + TickTiming::kTickMs - 1) / TickTiming::kTickMs;
            Py_BEGIN_ALLOW_THREADS
            lease->waitTicks((unsigned long long)needTicks, holdMs + 2000);
            Py_END_ALLOW_THREADS
        }
    }
    // 醒来重取 lp：按住期间可能断线/重连，旧指针已失效（UAF）。
    ClientInstance* ci2 = g_client_instance;
    LocalPlayer* lp2 = ci2 ? ci2->getLocalPlayer() : nullptr;
    if (!lp2) Py_RETURN_NONE;
    lp2->removeInputs(press);
    if (!release.empty()) {
        lp2->addInputs(release);
        {
            ClientInstance::Lease lease = g_client_acquire();
            if (lease) {
                Py_BEGIN_ALLOW_THREADS
                lease->waitTicks(1, 2000);
                Py_END_ALLOW_THREADS
            }
        }
        ci2 = g_client_instance;
        lp2 = ci2 ? ci2->getLocalPlayer() : nullptr;
        if (lp2) lp2->removeInputs(release);   // 释放类输入只保持一个 tick
    }
    Py_RETURN_NONE;
}

// B2：一次性按键的时长由宿主定义（唯一来源 = LocalPlayer.h 的 TickTiming）。
// 插件硬编码 0.2 秒会在宿主调整 kOneShotTicks 时静默漂移，故由本接口给出真实值。
static PyObject* engine_get_one_shot_ticks(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    return PyLong_FromLong(TickTiming::kOneShotTicks);
}
static PyObject* engine_get_tick_ms(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    return PyLong_FromLong(TickTiming::kTickMs);
}

static PyMethodDef kMovementMethods[] = {
    {"add_head_x", add_head_x, METH_VARARGS, ""},
    {"add_head_y", add_head_y, METH_VARARGS, ""},
    {"get_head_x", get_head_x, METH_NOARGS, ""},
    {"get_head_y", get_head_y, METH_NOARGS, ""},
    {"add_pot_x", add_pot_x, METH_VARARGS, ""},
    {"add_pot_y", add_pot_y, METH_VARARGS, ""},
    {"add_pot_z", add_pot_z, METH_VARARGS, ""},
    {"set_pot", set_pot, METH_VARARGS, "set_pot(x, y, z) — 原子绝对写本地预测坐标，一次调用只推一帧"},
    {"add_pot", add_pot, METH_VARARGS, "add_pot(dx, dy, dz) — 原子相对位移（三轴一次写、一次推），斜向移动不会被拆成两个包"},
    {"get_pot_x", get_pot_x, METH_NOARGS, ""},
    {"get_pot_y", get_pot_y, METH_NOARGS, ""},
    {"get_pot_z", get_pot_z, METH_NOARGS, ""},
    {"get_pot_local", get_pot_local, METH_NOARGS,
     "get_pot_local() -> (x, y, z, server_confirmed) — 本地预测坐标（写后立即可读）；未就绪返回 None"},
    {"move", move, METH_VARARGS, ""},
    {"key_down", engine_key_down, METH_VARARGS, "key_down(key) — 模拟按键按下（key 为按键名 / PlayerAuthInputData 整数，或它们的 list）"},
    {"key_up", engine_key_up, METH_VARARGS, "key_up(key) — 模拟按键释放（参数形式同 key_down）"},
    {"key_press", engine_key_press, METH_VARARGS,
     "key_press(key, hold_ms=200) — 语义化按键：内部展开服务端认的整组位（jump=JUMPING+JUMP_DOWN 等），保持 hold_ms 后自动松开"},
    {"get_one_shot_ticks", engine_get_one_shot_ticks, METH_NOARGS, "get_one_shot_ticks() -> int — 一次性按键保持的 tick 数（当前 4）"},
    {"get_tick_ms", engine_get_tick_ms, METH_NOARGS, "get_tick_ms() -> int — 心跳 tick 周期（毫秒，当前 50）"},
    {NULL, NULL, 0, NULL}
};

int EngineRegisterMovementMethods(PyObject* module) {
    return EngineAddMethods(module, kMovementMethods);
}
