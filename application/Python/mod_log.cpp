#include "mod_log.h"
#include "StartupParams.h"
#include "Logger.h"
#include "Py3Compat.h"
PyObject* log(PyObject* self, PyObject* args) {
    int number;
    char* text;
    Py_ssize_t text_len = 0;

    // 用 's#' 而非 's'：Python 3 的 str 可含内嵌 NUL，且我们需要真实字节长度。
    // 's#' 在 Py3 下返回 UTF-8 缓冲区（这正是 Logger 需要的编码）。
    if (!PyArg_ParseTuple(args, "is#", &number, &text, &text_len)) {
        return NULL;
    }

    // 控制台已由 application.cpp 设为 CP_UTF8 + stdout 二进制模式，Logger 必须原样输出 UTF-8；
    // **不能再做 Utf8ToGbk**（GBK 字节被按 UTF-8 解码会显示成乱码）。显式带长度，避免内嵌 NUL 截断。
    Logger::getInstance().log(number, std::string("[Python]") + std::string(text, (size_t)text_len));
    Py_RETURN_NONE;
}

static PyMethodDef EngineMethods[] = {
    {"log", log, METH_VARARGS, "output log info"},
    {NULL, NULL, 0, NULL}
};

// Module init (Python 3)
static struct PyModuleDef mod_log_module = { PyModuleDef_HEAD_INIT, "mod_log", NULL, -1, EngineMethods };
PyMODINIT_FUNC PyInit_mod_log(void) {
    return PyModule_Create(&mod_log_module);
}