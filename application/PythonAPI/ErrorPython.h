#pragma once

#include <Python.h>
#include <string>

extern PyObject* ApiBotError;
extern PyObject* ApiNbtError;
extern PyObject* ApiPacketError;
extern PyObject* ApiConnectionError;
// 「未就绪」的两种可区分形态（B3/B4）。二者都继承 ApiConnectionError：
// 既有 `except api_errors.ConnectionError` 写法继续生效，新代码可再细分。
//   * ApiNotReadyError      —— 从未进入游戏（主菜单 / 还没收到 StartGame），应等待、不计数
//   * ApiDisconnectedError  —— 进过游戏之后掉线或被拆线，应重连 / 告警
extern PyObject* ApiNotReadyError;
extern PyObject* ApiDisconnectedError;
extern PyObject* ApiCryptoError;
extern PyObject* ApiClientError;
extern PyObject* ApiTimeoutError;

inline void SetApiError(PyObject* type, const std::string& message)
{
    PyErr_SetString(type ? type : PyExc_RuntimeError, message.c_str());
}
