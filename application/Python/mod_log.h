#pragma once

#include <Python.h>

#ifdef __cplusplus
extern "C" {
#endif

	// Python 模块初始化入口
	//PyMODINIT_FUNC initengine(void);
	PyMODINIT_FUNC PyInit_mod_log(void);

#ifdef __cplusplus
}
#endif