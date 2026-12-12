"""Vector 的 `tools` Python 模块（pybind11，定义在 Python/PythonToolsWrapper.cpp）。

⚠ 本模块名会抢占 sys.modules['tools']：调用方 `import tools` 拿到的一律是它。
链路遥测（net_*）与飞行控制（fly_*）为本工程扩展；tps/mspt/pos_* 见 .pyi 说明。
"""
from typing import Any

def net_latency() -> int:
    """当前往返延迟（毫秒）。未连接或尚无样本时为 -1。"""
    ...
def net_connected() -> bool:
    """当前是否已与游戏服务端建立连接。"""
    ...
def net_snapshot() -> dict[str, Any]:
    """完整链路快照：latency / loss / throughput / send_buffer / local_queue / packets。
    键名与 net_report(as_json=True) 的 JSON 键逐字一致。"""
    ...
def net_report(as_json: bool = ...) -> str:
    """链路报告。as_json=True 返回 JSON，否则返回可读文本。"""
    ...
def tps() -> str | float:
    """服务端 TPS。值为 0（未完成计算）时返回字符串 "未完成计算"，否则返回 float。
    主值 = 1 秒滑动窗口 TPS；多口径与 1/5/10 分钟平均值见 tps_detail()。"""
    ...
def tps_detail() -> dict[str, Any]:
    """服务端 TPS 高精度多口径（dict，全部保留 1 位小数）：
    ready —— 1s 窗口是否已算出（False 时数值字段全 0）；
    instant / window / ewma —— 单间隔 / 1s 窗口 / EWMA(1/8) 三口径；
    min / max —— 1s 窗口内 instant 的极值；
    avg_1m / avg_5m / avg_10m —— 1 / 5 / 10 分钟窗口平均 TPS；
    avg_1m_ready / avg_5m_ready / avg_10m_ready —— 对应长窗口是否已覆盖；
    target —— 理论峰值 20.0。全部 clamp 到 40。"""
    ...
def mspt() -> dict[str, Any]:
    """服务端 MSPT（毫秒每刻，dict；耗时字段均保留 2 位小数，-1 = 未完成计算）。
    第 101 轮起**只含服务端口径**（原 local_ms / work_* 本机口径已删除）：
    server_ms —— 1s 窗口口径（主值，= 1000 / 服务端 TPS）；
    server_ms_instant / server_ms_ewma —— 单间隔 / 最平滑口径；
    server_ms_min / server_ms_max —— 最快 / 最慢刻（与 TPS 极值方向相反）；
    server_ms_avg_1m / _avg_5m / _avg_10m —— 1 / 5 / 10 分钟窗口平均 MSPT；
    server_ready / avg_1m_ready / avg_5m_ready / avg_10m_ready —— 就绪状态；
    ok —— 服务端 MSPT 是否可用（= server_ready）；target_ms —— 理论基准 50.0。"""
    ...
def platform() -> str:
    """运行平台标签：Windows / Linux / Termux(Android)。"""
    ...
def parse_raw_text(raw: str) -> str:
    """把游戏下发的 rawtext JSON 转成纯文本；解析失败/非 rawtext 结构时原样返回入参。"""
    ...
def pos_sync(enabled: bool | None = ...) -> bool:
    """读取或设置「位置同步」开关；传 None 只读。返回当前值。"""
    ...
def pos_gravity(enabled: bool | None = ...) -> bool:
    """读取或设置「重力位置回填」开关；传 None 只读。返回当前值。"""
    ...
def fly_enable(enabled: bool | None = ...) -> bool:
    """读取或设置飞行总开关；传 None 只读。返回当前值。"""
    ...
def fly_status() -> dict[str, Any]:
    """飞行状态快照。"""
    ...
def fly_start() -> bool:
    """开始飞行（会自动打开总开关）。"""
    ...
def fly_stop() -> bool:
    """停止飞行。"""
    ...
def fly_move(dx: float, dy: float, dz: float) -> None:
    """按增量移动。"""
    ...
def fly_jump(hold: bool) -> None:
    """跳跃（hold 为持续按住）。"""
    ...
def fly_down(hold: bool) -> None:
    """下降（hold 为持续按住）。"""
    ...
def fly_rotate(pitch: float, yaw: float, seconds: float) -> None:
    """在 seconds 秒内转到指定 pitch/yaw。"""
    ...
def fly_raw_flags(mode: int | None = ...) -> int:
    """读取或设置原始飞行标志位；传 None 只读。返回当前值。"""
    ...

# ---- auto-generated: C-side functions not hand-declared (see _gen_pyi_gaps.py) ----
def quit_game(*args: Any, **kwargs: Any) -> Any: ...
def quit_status(*args: Any, **kwargs: Any) -> Any: ...
