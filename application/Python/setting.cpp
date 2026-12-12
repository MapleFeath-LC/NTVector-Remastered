#include "setting.h"
#include "StartupParams.h"
#include "Base64Cpp.h"
#include "Py3Compat.h"
PyObject* getuid(PyObject* self, PyObject* args) {
    return PyTextFromGbk(Params::UserID);
}
PyObject* gettoken(PyObject* self, PyObject* args) {
    // token 可能被 OnlineReport 的刷新线程改写，走加锁访问器取快照。
    return PyTextFromGbk(Params::GetToken());
}
PyObject* getentityid(PyObject* self, PyObject* args) {
    // 账号级 entity_id：由在线 token 刷新从 /authentication/update 响应里取得。
    // 尚未取得（或 token 刷新从未成功）时返回空串。
    return PyTextFromGbk(Params::GetAuthEntityId());
}
PyObject* getplayerid(PyObject* self, PyObject* args) {
    return PyTextFromGbk(std::to_string(Params::PlayerEntityID));
}
PyObject* getengineversion(PyObject* self, PyObject* args) {
    return PyTextFromGbk(Params::EngineVersion);
}
PyObject* getpatchversion(PyObject* self, PyObject* args) {
    return PyTextFromGbk(Params::PatchVersion);
}
PyObject* getplayername(PyObject* self, PyObject* args) {
    // Params::DisplayName 以 UTF-8 保存（JsonCpp 读 JSON 配置，或 CLI --DisplayName
    // 经 gbkToUtf8 转换），此处按 UTF-8 解码。按 GBK 解码会把中文昵称变成乱码。
    return PyTextFromUtf8(Params::DisplayName);
}

static PyMethodDef EngineMethods[] = {
    {"get_token", gettoken, METH_VARARGS, "get login token"},
    {"get_entity_id", getentityid, METH_VARARGS, "get account entity id (online-report refreshed)"},
    {"get_playerid", getplayerid, METH_VARARGS, "get player entity id"},
    {"get_engine_version", getengineversion, METH_VARARGS, "get engine version"},
    {"get_patch_version", getpatchversion, METH_VARARGS, "get patch version"},
    {"get_uid", getuid, METH_VARARGS, "get login uid"},
    {"get_name", getplayername, METH_VARARGS, "get player name"},
    {NULL, NULL, 0, NULL} // 结束标记
};

// Module init (Python 3)
static struct PyModuleDef setting_module = { PyModuleDef_HEAD_INIT, "setting", NULL, -1, EngineMethods };
PyMODINIT_FUNC PyInit_setting(void) {
    return PyModule_Create(&setting_module);
}