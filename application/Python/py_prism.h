#pragma once
#include <Python.h>
#include <cstddef>

#ifdef __cplusplus
extern "C" {
#endif
    PyMODINIT_FUNC PyInit_prism(void);
    // 子模块方法表（定义在 py_prism_game.cpp 中）
    PyMethodDef* get_prism_game_methods(void);
#ifdef __cplusplus
}

//  可跨 TU 复用的 prism 实现
// prism 是命令往返（发送 + 退避等待 + 响应解析）的唯一实现；tooldelta 侧只做参数形态转换 /
// 结果整形。签名同 Python 方法（self 可传 NULL）。
PyObject* prism_sendwocmd(PyObject* self, PyObject* args);
PyObject* prism_sendcmd_with_resp(PyObject* self, PyObject* args);
PyObject* prism_sendwscmd_with_resp(PyObject* self, PyObject* args);
PyObject* prism_is_cmd_success(PyObject* self, PyObject* args);
PyObject* prism_send_targeted(PyObject* self, PyObject* args);
PyObject* prism_get_score(PyObject* self, PyObject* args);
PyObject* prism_get_multi_score(PyObject* self, PyObject* args);
PyObject* prism_get_target(PyObject* self, PyObject* args);
PyObject* prism_get_item(PyObject* self, PyObject* args);
PyObject* prism_get_player_pos(PyObject* self, PyObject* args);
PyObject* prism_get_pos_xyz(PyObject* self, PyObject* args);
PyObject* prism_get_player_list(PyObject* self, PyObject* args);
PyObject* prism_is_op(PyObject* self, PyObject* args);
PyObject* prism_wait_msg(PyObject* self, PyObject* args);
PyObject* prism_chat_offer(PyObject* self, PyObject* args);
PyObject* prism_query_player_inventory(PyObject* self, PyObject* args);
PyObject* prism_get_ticking_area_list(PyObject* self, PyObject* args);
PyObject* prism_get_block_name(PyObject* self, PyObject* args);
PyObject* prism_player_chat(PyObject* self, PyObject* args);
PyObject* prism_player_effect(PyObject* self, PyObject* args);

// 等待一次命令响应：最多阻塞 wait_slice_ms 毫秒，响应到达时由条件变量立即唤醒；
// 不判超时（由调用方外层 while 判 deadline）。返回非空即拿到响应（调用方负责 FreeMem）。
// 必须在 Py_BEGIN_ALLOW_THREADS 块内调用（内部会阻塞）。
char* prism_wait_cmd_response(int& wait_slice_ms);

#endif  // __cplusplus
