#pragma once
// engine 模块的分文件注册接缝。
//
// 背景：engine.cpp 曾经把所有接口塞在一个 PyMethodDef 表里，文件超过 4000 行。
// 现在按主题拆成 engine_*.cpp：每个文件自带 PyMethodDef 表，并在 PyInit_engine
// 里调用对应的 EngineRegisterXxxMethods(module) 追加到已创建的模块对象上。
//
// 约束：
//   · 只在 PyInit_engine 里调用一次；重复注册会让后注册的覆盖先注册的。
//   · PyModule_AddObject 会偷走引用，失败时这里负责释放。

#include <Python.h>

// 把 defs 里的每个方法注册到 module；defs 必须以 {NULL, NULL, 0, NULL} 结尾。
inline int EngineAddMethods(PyObject* module, PyMethodDef* defs) {
    for (PyMethodDef* d = defs; d->ml_name != NULL; ++d) {
        PyObject* fn = PyCFunction_New(d, NULL);
        if (!fn) return -1;
        if (PyModule_AddObject(module, d->ml_name, fn) != 0) {
            Py_DECREF(fn);
            return -1;
        }
    }
    return 0;
}

// engine_query.cpp —— 命令式查询（背包 / 物品数量 / 玩家坐标）
int EngineRegisterQueryMethods(PyObject* module);

// engine_command.cpp —— 命令流水线（command_silent / command_wait / command_exec 等）
int EngineRegisterCommandMethods(PyObject* module);

// engine_container.cpp —— 容器 / 物品事务（ItemStackRequest）
int EngineRegisterContainerMethods(PyObject* module);

// engine_movement.cpp —— 移动 / 视角 / 按键模拟
int EngineRegisterMovementMethods(PyObject* module);
