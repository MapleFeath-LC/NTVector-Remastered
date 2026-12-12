#pragma once
#include <Python.h>

// tooldelta 扩展：命令方块中继（原生实现，替代 Python 版 wows命令方块中转站）。
// 由 py_tooldelta.cpp 通过 get_td_cbrelay_methods() 拼接进 tooldelta 模块。
#ifdef __cplusplus
extern "C" {
#endif
PyMethodDef* get_td_cbrelay_methods(void);
#ifdef __cplusplus
}
#endif
