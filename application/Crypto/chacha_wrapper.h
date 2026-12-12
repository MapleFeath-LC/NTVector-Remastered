// chacha_wrapper.h
#pragma once

#include <Python.h>

#ifdef __cplusplus
extern "C" {
#endif
	// Python 模块初始化入口
	PyMODINIT_FUNC PyInit__chacha(void);

#ifdef __cplusplus
}
#endif