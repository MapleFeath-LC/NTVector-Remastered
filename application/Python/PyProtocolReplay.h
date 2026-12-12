#pragma once

// 建连重放：把 Python 侧登记过的协议监听（engine.register_protocol_event /
// register_structured_protocol_event）重新挂到新建的 ConnectInstance 上。
//
// 定义在 Python/engine.cpp；调用点 = Network/ConnectInstance.cpp 的构造函数末尾
// （NetherNetConnectInstance 继承 ConnectInstance，构造时同样走到这里）。
// ⚠ 内部自行 PyGILState_Ensure，可从任意线程调用；Python 未初始化时直接返回。
class ConnectInstance;
void ReplayPythonProtocolEvents(ConnectInstance* conn);
