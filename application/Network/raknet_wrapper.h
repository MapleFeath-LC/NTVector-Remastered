// raknet_wrapper.h
#pragma once

#include <Python.h>

#ifdef __cplusplus
extern "C" {
#endif
	// Python 模块初始化入口
	PyMODINIT_FUNC PyInit__raknet(void);

#ifdef __cplusplus
}
#endif