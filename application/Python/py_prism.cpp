//  py_prism.cpp —— 独立的 prism Python 模块。
//  来源：prism-toolbox-bot 插件开发文档的 game.* 系列函数；与 tooldelta 模块完全分离。
#define _HAS_STD_BYTE 0
#include <Python.h>
#include <cstddef>

#include "py_prism.h"
#include "py_tooldelta_shared.h"

// 子模块方法表（定义在 py_prism_game.cpp 中 —— prism-toolbox-bot 的 game.* 对齐层）
extern "C" PyMethodDef* get_prism_game_methods(void);

#if PY_MAJOR_VERSION >= 3
static struct PyModuleDef prism_module = {
    PyModuleDef_HEAD_INIT,
    "prism",
    "Prism toolbox bot API module (game control / bot actions / player queries)",
    -1,
    NULL, NULL, NULL, NULL, NULL
};
#endif

extern "C" {

#if PY_MAJOR_VERSION >= 3
PyMODINIT_FUNC PyInit_prism(void) {
    PyObject* m = PyModule_Create(&prism_module);
    if (!m) return NULL;
    PyModule_AddFunctions(m, get_prism_game_methods());
    return m;
}
#else
void initprism(void) {
    PyObject* m = Py_InitModule("prism", NULL);
    if (m) {
        PyModule_AddFunctions(m, get_prism_game_methods());
    }
}
#endif

}
