#include "chacha_wrapper.h"
#include "ErrorPython.h"
#include <Python.h>
#include "ChaChaX.h"
#include <new>   // S89：std::bad_alloc

#ifdef __cplusplus
extern "C" {
#endif
    extern PyTypeObject PyChaChaX_Type;
    // ChaChaX 对象的 Python 封装结构
    typedef struct {
        PyObject_HEAD
            ChaChaX* chacha;  // 实际的C++对象指针
    } PyChaChaX;

    // 辅助函数：_chacha.delete(ct)
    static PyObject* chacha_delete(PyObject* self, PyObject* args) {
        PyObject* py_obj = NULL;
        if (!PyArg_ParseTuple(args, "O", &py_obj))
            return NULL;

        // 检查是否是PyChaChaX类型
        if (Py_TYPE(py_obj) != &PyChaChaX_Type) {
            PyErr_SetString(PyExc_TypeError, "Expected ChaChaX object");
            return NULL;
        }

        PyChaChaX* chacha_obj = (PyChaChaX*)py_obj;
        if (chacha_obj->chacha) {
            delete chacha_obj->chacha;  // 删除C++对象
            chacha_obj->chacha = NULL;
        }

        Py_RETURN_NONE;
    }

    // 辅助函数：_chacha.get_chacha()
    static PyObject* chacha_get_chacha(PyObject* self, PyObject* args) {
        uint32_t rounds;
        PyObject* key_bytes;

        if (!PyArg_ParseTuple(args, "IO", &rounds, &key_bytes))
            return NULL;

        // 检查key是否为bytes类型
        if (!PyBytes_Check(key_bytes)) {
            PyErr_SetString(PyExc_TypeError, "Key must be bytes");
            return NULL;
        }

        // 检查key长度
        Py_ssize_t key_len = PyBytes_Size(key_bytes);
        if (key_len < 32) {
            PyErr_SetString(PyExc_ValueError, "Key must be at least 32 bytes");
            return NULL;
        }

        // 创建Python对象
        PyChaChaX* py_chacha = PyObject_New(PyChaChaX, &PyChaChaX_Type);
        if (!py_chacha)
            return NULL;

        // S89：先置空再 new —— PyObject_New 不清零扩展字段，若 new 抛 bad_alloc
        // 就走下面的 DECREF，dealloc 必须看到 NULL 才不会 delete 野指针。
        py_chacha->chacha = NULL;

        // 创建C++对象
        uint8_t* key_data = (uint8_t*)PyBytes_AsString(key_bytes);
        if (!key_data) {
            Py_DECREF((PyObject*)py_chacha);
            return NULL;
        }

        // S89：C++ new 抛出的 std::bad_alloc 不能穿出 Python C API
        // （穿出后解释器不会接手，最终 terminate）。转换为 Python 的 MemoryError。
        try {
            py_chacha->chacha = new ChaChaX(rounds, key_data);
        }
        catch (const std::bad_alloc&) {
            Py_DECREF((PyObject*)py_chacha);
            return PyErr_NoMemory();
        }

        return (PyObject*)py_chacha;
    }

    // 辅助函数：ct.process(data)
    static PyObject* chacha_process(PyObject* self, PyObject* args) {
        PyObject* py_obj = NULL;
        PyObject* data_bytes = NULL;

        if (!PyArg_ParseTuple(args, "OO", &py_obj, &data_bytes))
            return NULL;

        // 检查参数类型
        if (Py_TYPE(py_obj) != &PyChaChaX_Type) {
            PyErr_SetString(PyExc_TypeError, "Expected ChaChaX object");
            return NULL;
        }

        // 检查数据是否为bytes
        if (!PyBytes_Check(data_bytes)) {
            PyErr_SetString(PyExc_TypeError, "Data must be bytes");
            return NULL;
        }

        PyChaChaX* chacha_obj = (PyChaChaX*)py_obj;
        if (!chacha_obj->chacha) {
            SetApiError(ApiCryptoError, "ChaChaX object already deleted");
            return NULL;
        }

        // 复制数据，processData 会直接修改原数据
        Py_ssize_t data_len = PyBytes_Size(data_bytes);
        // S89：malloc(0) 允许返回 NULL，原实现会把它当分配失败抛 MemoryError，
        // 让 process(b"") 无端失败。空输入本来就是无操作，直接返回空 bytes。
        if (data_len <= 0) {
            return PyBytes_FromStringAndSize(NULL, 0);
        }
        uint8_t* data = (uint8_t*)malloc((size_t)data_len);
        if (!data) {
            PyErr_SetString(PyExc_MemoryError, "Failed to allocate memory");
            return NULL;
        }

        memcpy(data, PyBytes_AsString(data_bytes), data_len);

        // 执行处理
        chacha_obj->chacha->processData(data, data_len);

        // 返回处理后的bytes
        PyObject* result = PyBytes_FromStringAndSize((char*)data, data_len);
        free(data);

        return result;
    }

    // Deallocator. The wrapper owns a heap-allocated ChaChaX; without a
    // tp_dealloc the C++ object leaked for every instance that Python GC'd
    // without an explicit _chacha.delete() call.
    static void chacha_dealloc(PyObject* self) {
        PyChaChaX* obj = (PyChaChaX*)self;
        if (obj->chacha) {
            delete obj->chacha;
            obj->chacha = NULL;
        }
        Py_TYPE(self)->tp_free(self);
    }

    // 方法表
    static PyMethodDef ChaChaMethods[] = {
        {"get_chacha", chacha_get_chacha, METH_VARARGS, "Create ChaChaX object"},
        {"delete", chacha_delete, METH_VARARGS, "Delete ChaChaX object"},
        {"process", chacha_process, METH_VARARGS, "Process data"},
        {NULL, NULL, 0, NULL}
    };

    // PyTypeObject (Python 3) - fields assigned in PyInit__chacha
    PyTypeObject PyChaChaX_Type = { PyVarObject_HEAD_INIT(NULL, 0) };

    // Module init (Python 3)
    static struct PyModuleDef _chacha_module = { PyModuleDef_HEAD_INIT, "_chacha", NULL, -1, ChaChaMethods };
    PyMODINIT_FUNC PyInit__chacha(void) {
        PyChaChaX_Type.tp_name = "_chacha.ChaChaX";
        PyChaChaX_Type.tp_basicsize = sizeof(PyChaChaX);
        PyChaChaX_Type.tp_flags = Py_TPFLAGS_DEFAULT;
        PyChaChaX_Type.tp_doc = "ChaChaX wrapper object";
        PyChaChaX_Type.tp_new = PyType_GenericNew;
        PyChaChaX_Type.tp_dealloc = chacha_dealloc;
        if (PyType_Ready(&PyChaChaX_Type) < 0)
            return NULL;

        PyObject* module = PyModule_Create(&_chacha_module);
        if (!module)
            return NULL;

        Py_INCREF(&PyChaChaX_Type);
        PyModule_AddObject(module, "ChaChaX", (PyObject*)&PyChaChaX_Type);
        return module;
    }

#ifdef __cplusplus
}
#endif
