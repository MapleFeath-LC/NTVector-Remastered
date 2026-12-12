#pragma once

#include <Python.h>

#ifdef __cplusplus
extern "C" {
#endif

	// 对外导出的方法
	PyObject* decrypt_with_tail(PyObject* self, PyObject* args);
	PyObject* encrypt_with_tail(PyObject* self, PyObject* args);

	// Python 模块初始化函数
	//PyMODINIT_FUNC initengine(void);
	PyMODINIT_FUNC PyInit_utility(void);

#ifdef __cplusplus
}
#endif
