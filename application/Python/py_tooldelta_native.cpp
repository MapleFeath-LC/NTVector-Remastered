//  py_tooldelta_native.cpp —— tooldelta 模块的 Vector 原生扩展
//  只放 neolib（NeoLib C-API 的 1:1 镜像层）没有等价实现的函数。
#define _HAS_STD_BYTE 0
#include <Python.h>
#include <string>
#include <vector>
#include <stdint.h>
#include <cstddef>
#include "NeoLib.h"

extern "C" void FreeMem(void* p);

// PyDict_SetItemString 不窃取 value 引用 —— 直接内联 PyLong_FromLong(...) 会每字段泄漏一个对象。
static inline void td_dict_set(PyObject* dict, const char* key, PyObject* value) {
    if (!dict || !value) { Py_XDECREF(value); PyErr_Clear(); return; }
    int rc = PyDict_SetItemString(dict, key, value);
    Py_DECREF(value);
    (void)rc;
}

// get_player_state(playername) -> dict|None —— 一次取回 16 项能力/状态位
static PyObject* td_get_player_state(PyObject* self, PyObject* args) {
    (void)self;
    const char* name;
    if (!PyArg_ParseTuple(args, "s", &name)) return NULL;
    char* uuid = GetPlayerByName((char*)name);
    if (!uuid || !*uuid) { if (uuid) FreeMem(uuid); Py_RETURN_NONE; }
    PyObject* d = PyDict_New();
    if (!d) { FreeMem(uuid); return NULL; }
    td_dict_set(d, "is_op", PyBool_FromLong((long)PlayerIsOP(uuid)));
    td_dict_set(d, "can_build", PyBool_FromLong((long)PlayerCanBuild(uuid)));
    td_dict_set(d, "can_mine", PyBool_FromLong((long)PlayerCanMine(uuid)));
    td_dict_set(d, "can_open_containers", PyBool_FromLong((long)PlayerCanOpenContainers(uuid)));
    td_dict_set(d, "can_attack_players", PyBool_FromLong((long)PlayerCanAttackPlayers(uuid)));
    td_dict_set(d, "can_attack_mobs", PyBool_FromLong((long)PlayerCanAttackMobs(uuid)));
    td_dict_set(d, "can_operator_commands", PyBool_FromLong((long)PlayerCanOperatorCommands(uuid)));
    td_dict_set(d, "can_teleport", PyBool_FromLong((long)PlayerCanTeleport(uuid)));
    td_dict_set(d, "is_flying", PyBool_FromLong((long)PlayerStatusFlying(uuid)));
    td_dict_set(d, "may_fly", PyBool_FromLong((long)PlayerStatusMayFly(uuid)));
    td_dict_set(d, "invulnerable", PyBool_FromLong((long)PlayerStatusInvulnerable(uuid)));
    td_dict_set(d, "online", PyBool_FromLong((long)PlayerOnline(uuid)));
    td_dict_set(d, "runtime_id", PyLong_FromUnsignedLongLong((PY_LONG_LONG)PlayerEntityRuntimeID(uuid)));
    td_dict_set(d, "unique_id", PyLong_FromLongLong((PY_LONG_LONG)PlayerEntityUniqueID(uuid)));
    td_dict_set(d, "build_platform", PyLong_FromLong((long)PlayerBuildPlatform(uuid)));
    FreeMem(uuid);
    return d;
}

// player_set_ability(playername, ability, value) -> None
static PyObject* td_player_set_ability(PyObject* self, PyObject* args) {
    (void)self;
    const char* name; const char* ability; int value;
    if (!PyArg_ParseTuple(args, "ssi", &name, &ability, &value)) return NULL;
    char* uuid = GetPlayerByName((char*)name);
    if (!uuid || !*uuid) { if (uuid) FreeMem(uuid); Py_RETURN_NONE; }
    GoUint8 v = (GoUint8)(value ? 1 : 0);
    std::string a = ability;
    if (a == "build") PlayerSetBuild(uuid, v);
    else if (a == "mine") PlayerSetMine(uuid, v);
    else if (a == "doors_and_switches") PlayerSetDoorsAndSwitches(uuid, v);
    else if (a == "open_containers") PlayerSetOpenContainers(uuid, v);
    else if (a == "attack_players") PlayerSetAttackPlayers(uuid, v);
    else if (a == "attack_mobs") PlayerSetAttackMobs(uuid, v);
    else if (a == "operator_commands") PlayerSetOperatorCommands(uuid, v);
    else if (a == "teleport") PlayerSetTeleport(uuid, v);
    FreeMem(uuid);
    Py_RETURN_NONE;
}

// get_client_is_op() -> int —— 本地玩家 OP 位（-1 未知 / 0 无 / 1 有）
// 与 is_op(robotname) 等价但不等 PlayerList(63)，进服即可用。
static PyObject* td_get_client_is_op(PyObject* self, PyObject* args) {
    (void)self; (void)args;
    return PyLong_FromLong(GetClientIsOp());
}

static PyMethodDef td_native_methods[] = {
    {"get_client_is_op",   td_get_client_is_op,   METH_NOARGS,  "get_client_is_op() -> int（-1=尚未同步/未知, 0=无 OP, 1=有 OP）"},
    {"get_player_state",   td_get_player_state,   METH_VARARGS, "get_player_state(playername) -> dict|None"},
    {"player_set_ability", td_player_set_ability, METH_VARARGS, "player_set_ability(playername, ability, value) -> None"},
    {NULL, NULL, 0, NULL}
};

extern "C" PyMethodDef* get_td_native_methods(void) { return td_native_methods; }
