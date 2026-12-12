
#include "PythonUtils.h"

PyCodeObject* PythonUtils::ReadMarshalCodeObject(char* code, int length)
{// 跳过 .pyc 文件头
    if (length < 8) {
        PyErr_SetString(PyExc_ValueError, "Invalid .pyc file: too short");
        return NULL;
    }

    const char* marshaled_data = code;
    Py_ssize_t marshaled_length = length;

    // 走「字符串 → marshal.loads」：不必构造 FILE* 或模拟文件对象，
    // CPython 2.7 起都支持。

    PyObject* string_obj = PyBytes_FromStringAndSize(marshaled_data, marshaled_length);
    if (!string_obj) {
        return NULL;
    }

    // marshal.loads 是稳定入口（另一个按流读的接口各版本行为不一致）。

    // 延迟导入 marshal 模块
    PyObject* marshal_module = PyImport_ImportModule("marshal");
    if (!marshal_module) {
        Py_DECREF(string_obj);
        return NULL;
    }

    PyObject* loads_func = PyObject_GetAttrString(marshal_module, "loads");
    Py_DECREF(marshal_module);
    if (!loads_func) {
        Py_DECREF(string_obj);
        return NULL;
    }

    PyObject* code_obj = PyObject_CallFunctionObjArgs(loads_func, string_obj, NULL);
    Py_DECREF(loads_func);
    Py_DECREF(string_obj);

    if (!code_obj || !PyCode_Check(code_obj)) {
        if (code_obj) Py_DECREF(code_obj);
        // ⚠ 必须显式设异常：code_obj 非空但不是 code 对象时（.pyc 载荷被截断/
        //   混淆/根本不是 marshal 数据）上面没有任何调用会设异常，此时 return NULL
        //   会让调用方（或 CPython 自身）报 "returned NULL without setting an
        //   exception" 这种把真实原因藏起来的 SystemError。
        PyErr_SetString(PyExc_TypeError,
                        "Invalid .pyc payload: marshal.loads did not return a code object");
        return NULL;
    }

    return (PyCodeObject*)code_obj;
}