# -*- coding: utf-8 -*-
"""事件回调注册与派发（对齐 ToolDelta ``tooldelta.event_cbs``）。

本模块持有**唯一的**回调注册表 ``_state``，因此所有访问都必须经由本包
（``tooldelta_framework.event_cbs``）—— 若从别处再导入一份同名模块，
会出现两个注册表各记一半、回调永不触发的隐性错误。
"""
import threading
from . import constants
from .utils import string_types


def reload():
    """Reset all event dictionaries."""
    _state["on_preload_cbs"].clear()
    _state["on_active_cbs"].clear()
    _state["on_player_join_cbs"].clear()
    _state["on_player_pre_join_cbs"].clear()
    _state["on_player_leave_cbs"].clear()
    _state["on_chat_cbs"].clear()
    _state["on_death_cbs"].clear()
    _state["on_attack_cbs"].clear()
    _state["on_sleep_cbs"].clear()
    _state["on_weather_cbs"].clear()
    _state["on_frame_exit_cbs"].clear()
    _state["on_reloaded_cbs"].clear()
    _state["dict_packet_funcs"].clear()
    _state["bytes_packet_funcs"].clear()
    _state["broadcast_listener"] = []


def _run_by_priority(cbs, event):
    """按优先级**降序**执行 ``[(priority, callback), ...]``，返回第一个非 None 结果。

    两点与 ToolDelta 的差异（都是有意的）：
    1. ToolDelta 的 ``run_by_priority`` 在回调返回 ``True`` 时**中断**（阻断语义）；
       本实现改为「执行全部回调」—— 因为插入顺序里多个插件可能监听同一条命令，
       先注册者返回 True 就把后来者全部跳过，是插件间互相「吃掉」事件的常见成因。
    2. ToolDelta 的 ``listeners`` 是 ``dict[priority] -> [(plugin, cb)]``；
       本实现用扁平 ``[(priority, cb)]``，``onerr`` 由内部 :func:`_log_error` 承担。

    优先级：函数名承诺了 priority，原实现却按插入顺序遍历（priority 被静默忽略）。
    这里补上降序排列，并且**只在真的乱序时才排序**（当前所有注册都用 0，走快路径，
    不引入每次派发的排序开销）。``key=`` 是必需的：默认元组比较会在优先级相同时
    去比两个函数对象，直接抛 TypeError。
    """
    ordered = cbs
    if len(cbs) > 1:
        prev = cbs[0][0]
        for item in cbs[1:]:
            if item[0] > prev:      # 出现升序逆序 => 需要重排
                ordered = sorted(cbs, key=lambda pair: -pair[0])
                break
            prev = item[0]

    first_result = None
    for priority, callback in ordered:
        try:
            result = callback(event)
            if result is not None and first_result is None:
                first_result = result
        except Exception as e:
            from .utils import _log_error
            _log_error("event_cb", e)
    return first_result


# 对外公开名（ToolDelta 里叫 run_by_priority）。签名与 ToolDelta 不同，见上。
run_by_priority = _run_by_priority


# Internal state (initialized lazily)
_state = {
    "on_preload_cbs": [],
    "on_active_cbs": [],
    "on_player_join_cbs": [],
    "on_player_pre_join_cbs": [],
    "on_player_leave_cbs": [],
    "on_chat_cbs": [],
    "on_death_cbs": [],
    "on_attack_cbs": [],
    "on_sleep_cbs": [],
    "on_weather_cbs": [],
    "on_frame_exit_cbs": [],
    "on_reloaded_cbs": [],
    # 按 packet_id 分发的包监听注册表：packet_id -> [(priority, func), ...]
    # （None 键 = 监听所有包；原实现是无差别 list，packet_id 被丢弃，
    #   每个监听者都会收到所有包并自行过滤）
    "dict_packet_funcs": {},
    "bytes_packet_funcs": {},
    "broadcast_listener": [],
}


def execute_active():
    """Trigger active callbacks."""
    return _run_by_priority(_state["on_active_cbs"], None)


def execute_preload():
    """Trigger preload callbacks."""
    return _run_by_priority(_state["on_preload_cbs"], None)


def execute_player_join(player):
    """Trigger player join callbacks."""
    evt = constants.ChatEvent(player=player, msg="")
    return _run_by_priority(_state["on_player_join_cbs"], evt)


def execute_player_pre_join(player):
    """Trigger player pre-join callbacks（玩家**即将**进入世界，进服确认之前）。

    ToolDelta 此处直接把 ``Player`` 对象交给回调；本实现为与本模块其它 execute_*
    保持一致，统一包成 :class:`constants.ChatEvent`（``evt.player`` 即玩家名），
    这样 ``@ListenPlayerJoin`` 与 ``@ListenPlayerPreJoin`` 的回调形参类型一致。

    注册表 ``on_player_pre_join_cbs`` 此前只被 ``reload()`` 清空、**无人写入也无人派发**
    （死状态）；本函数 + :func:`on_player_pre_join_cbs` 访问器 + ``frame.ListenPlayerPreJoin``
    才让它闭环。
    """
    evt = constants.ChatEvent(player=player, msg="")
    return _run_by_priority(_state["on_player_pre_join_cbs"], evt)


def execute_chat(player, msg):
    """Trigger chat callbacks."""
    evt = constants.ChatEvent(player=player, msg=msg)
    # 预计算一次小写消息：ListenCommand/ListenMessage 的匹配器复用，
    # 避免 N 个监听者各自对全文再 lower() 一遍
    evt.msg_lower = msg.lower() if isinstance(msg, string_types) else ""
    result = _run_by_priority(_state["on_chat_cbs"], evt)
    return result


def execute_death(player, death_type):
    """Trigger death callbacks."""
    evt = constants.DeathEvent(player=player, death_type=death_type)
    return _run_by_priority(_state["on_death_cbs"], evt)


def execute_attack(origin_player, target_player, weapon_name):
    """Trigger attack callbacks."""
    evt = constants.AttackEvent(
        origin_player=origin_player,
        target_player=target_player,
        weapon_name=weapon_name,
    )
    return _run_by_priority(_state["on_attack_cbs"], evt)


def execute_sleep(player):
    """Trigger sleep callbacks."""
    evt = constants.ChatEvent(player=player, msg="")
    return _run_by_priority(_state["on_sleep_cbs"], evt)


def execute_weather(weather_type):
    """Trigger weather callbacks."""
    evt = constants.ChatEvent(player="", msg=str(weather_type))
    return _run_by_priority(_state["on_weather_cbs"], evt)


def execute_player_leave(player):
    """Trigger player leave callbacks."""
    evt = constants.ChatEvent(player=player, msg="")
    return _run_by_priority(_state["on_player_leave_cbs"], evt)


def execute_frame_exit(frame_exit_event):
    """Trigger frame exit callbacks."""
    return _run_by_priority(_state["on_frame_exit_cbs"], frame_exit_event)


def execute_reloaded():
    """Trigger reloaded callbacks."""
    return _run_by_priority(_state["on_reloaded_cbs"], None)


def execute_dict_packet_funcs(pkt_id, data):
    """按 packet_id 分发 dict 包回调（注册时 packet_id=None 表示监听所有包）。"""
    func_map = _state["dict_packet_funcs"]
    cbs = func_map.get(pkt_id)
    wildcard = func_map.get(None)
    if not cbs and not wildcard:
        return None
    cb_data = {"id": pkt_id, "data": data}
    if cbs and wildcard:
        return _run_by_priority(cbs + wildcard, cb_data)
    return _run_by_priority(cbs or wildcard, cb_data)


def execute_bytes_packet_funcs(pkt_id, data):
    """按 packet_id 分发 bytes 包回调（注册时 packet_id=None 表示监听所有包）。"""
    func_map = _state["bytes_packet_funcs"]
    cbs = func_map.get(pkt_id)
    wildcard = func_map.get(None)
    if not cbs and not wildcard:
        return None
    cb_data = {"id": pkt_id, "data": data}
    if cbs and wildcard:
        return _run_by_priority(cbs + wildcard, cb_data)
    return _run_by_priority(cbs or wildcard, cb_data)


def execute_broadcast_event(evt, data):
    """Trigger broadcast listener callbacks."""
    if not _state["broadcast_listener"]:
        return None
    cb_data = {"event": evt, "data": data}
    return _run_by_priority(_state["broadcast_listener"], cb_data)


# Convenience accessors
on_preload_cbs = lambda: _state["on_preload_cbs"]
on_active_cbs = lambda: _state["on_active_cbs"]
on_player_join_cbs = lambda: _state["on_player_join_cbs"]
on_player_pre_join_cbs = lambda: _state["on_player_pre_join_cbs"]
on_player_leave_cbs = lambda: _state["on_player_leave_cbs"]
on_chat_cbs = lambda: _state["on_chat_cbs"]
on_death_cbs = lambda: _state["on_death_cbs"]
on_attack_cbs = lambda: _state["on_attack_cbs"]
on_sleep_cbs = lambda: _state["on_sleep_cbs"]
on_weather_cbs = lambda: _state["on_weather_cbs"]
on_frame_exit_cbs = lambda: _state["on_frame_exit_cbs"]
on_reloaded_cbs = lambda: _state["on_reloaded_cbs"]

# 包监听注册表访问器：
#   无参 -> 返回整个注册表（dict，向后兼容）
#   传 packet_id -> 返回该包 ID 的回调列表（不存在则创建；None = 全包监听桶）
_UNSET = object()
dict_packet_funcs = lambda packet_id=_UNSET: (
    _state["dict_packet_funcs"] if packet_id is _UNSET
    else _state["dict_packet_funcs"].setdefault(packet_id, [])
)
bytes_packet_funcs = lambda packet_id=_UNSET: (
    _state["bytes_packet_funcs"] if packet_id is _UNSET
    else _state["bytes_packet_funcs"].setdefault(packet_id, [])
)
broadcast_listener = lambda: _state["broadcast_listener"]
