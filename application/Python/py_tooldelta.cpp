//  py_tooldelta.cpp —— tooldelta 模块入口（聚合三张子方法表）
//    py_tooldelta_frame.cpp       <- ToolDelta frame.py
//    py_tooldelta_game_utils.cpp  <- ToolDelta game_utils.py
//    py_tooldelta_native.cpp      <- Vector 原生（neolib 未覆盖的能力）
//  新函数落到对应来源的文件；engine 只放宿主自身能力。
//  注意：PyModule_AddFunctions 遇重名**静默后者覆盖前者**，加函数前先查重。
#define _HAS_STD_BYTE 0
#include <Python.h>
#include <cstddef>

#include "py_tooldelta.h"
#include "py_tooldelta_shared.h"

// 子模块方法表（分别定义在 py_tooldelta_<来源>.cpp）
extern "C" PyMethodDef* get_td_frame_methods(void);       // frame.py
extern "C" PyMethodDef* get_td_game_utils_methods(void);  // game_utils.py
extern "C" PyMethodDef* get_td_native_methods(void);      // Vector 原生
extern "C" PyMethodDef* get_td_cbrelay_methods(void);     // 命令方块中继（原生）

// 本文件不定义任何函数；全部来自上面三张表。
static PyMethodDef tooldelta_methods[] = {
    {NULL, NULL, 0, NULL}
};

#if PY_MAJOR_VERSION >= 3
static struct PyModuleDef tooldelta_module = {
    PyModuleDef_HEAD_INIT,
    "tooldelta",
    "Vector tooldelta module (ToolDelta frame/game_utils + Vector native APIs)",
    -1,
    tooldelta_methods,
    NULL, NULL, NULL, NULL
};
#endif

extern "C" {

#if PY_MAJOR_VERSION >= 3
PyMODINIT_FUNC PyInit_tooldelta(void) {
    PyObject* m = PyModule_Create(&tooldelta_module);
    if (!m) return NULL;
    // Aggregate all source-tagged sub-module methods into the single "tooldelta" module.
    PyModule_AddFunctions(m, get_td_frame_methods());
    PyModule_AddFunctions(m, get_td_game_utils_methods());
    PyModule_AddFunctions(m, get_td_native_methods());
    PyModule_AddFunctions(m, get_td_cbrelay_methods());
    return m;
}
#else
void inittooldelta(void) {
    PyObject* m = Py_InitModule("tooldelta", tooldelta_methods);
    if (m) {
        PyModule_AddFunctions(m, get_td_frame_methods());
        PyModule_AddFunctions(m, get_td_game_utils_methods());
        PyModule_AddFunctions(m, get_td_native_methods());
        PyModule_AddFunctions(m, get_td_cbrelay_methods());
    }
}
#endif

}
