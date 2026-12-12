# -*- coding: utf-8 -*-
"""事件回调注册与派发（对齐 ToolDelta ``tooldelta.event_cbs``）。

注册表结构为 ``dict[priority, [(plugin, callback), ...]]``，与参考实现一致，
这样热重载时可以按插件实例精确移除回调。
"""

import threading
from typing import Callable

from . import constants
from .utils import _log_error, string_types

# 插件出错回调：``(插件名, 异常) -> None``（对齐 ToolDelta ``ON_ERROR_CB``）
ON_ERROR_CB = Callable[[str, Exception], None]

_lock = threading.RLock()


def _new_registry():
    return {}


def _new_packet_registry():
    return {}


_events = {
    "on_preload_cbs": _new_registry(),
    "on_active_cbs": _new_registry(),
    "on_player_join_cbs": _new_registry(),
    "on_player_pre_join_cbs": _new_registry(),
    "on_player_leave_cbs": _new_registry(),
    "on_chat_cbs": _new_registry(),
    "on_death_cbs": _new_registry(),
    "on_attack_cbs": _new_registry(),
    "on_sleep_cbs": _new_registry(),
    "on_weather_cbs": _new_registry(),
    "on_frame_exit_cbs": _new_registry(),
    "on_reloaded_cbs": _new_registry(),
    "on_broadcast_cbs": _new_registry(),
}

_packet_events = {
    "dict_packet_funcs": _new_packet_registry(),
    "bytes_packet_funcs": _new_packet_registry(),
}


def _plugin_name(plugin):
    if plugin is None:
        return ""
    if isinstance(plugin, str):
        return plugin
    return getattr(plugin, "name", "") or type(plugin).__name__


def _matches(owner, target, name):
    """回调归属判定：实例同一、插件名相同或模块名相同。"""
    if owner is target:
        return True
    if not name:
        return False
    if _plugin_name(owner) == name:
        return True
    return getattr(type(owner), "__module__", "") == name


def add_cb(registry_name, plugin, callback, priority=0):
    registry = _events[registry_name]
    with _lock:
        registry.setdefault(int(priority), []).append((plugin, callback))


def add_packet_cb(kind, packet_id, plugin, callback, priority=0):
    registry = _packet_events[kind]
    ids = packet_id
    if isinstance(ids, (list, tuple, set)):
        ids = list(ids)
    else:
        ids = [ids]
    with _lock:
        for pid in ids:
            registry.setdefault(pid, {}).setdefault(
                int(priority), []).append((plugin, callback))


def has_packet_cb(kind, packet_id):
    with _lock:
        return bool(_packet_events[kind].get(packet_id))


def packet_ids(kind):
    with _lock:
        return list(_packet_events[kind].keys())


def _snapshot(registry):
    """展开成按优先级降序的回调列表（调用方需已持 ``_lock``）。"""
    snapshot = []
    for priority in sorted(registry.keys(), reverse=True):
        snapshot.extend(registry[priority])
    return snapshot


def _run_snapshot(snapshot, args):
    """执行已展开的回调快照；返回 True 表示事件被拦截。"""
    for plugin, callback in snapshot:
        try:
            if callback(*args) is True:
                return True
        except Exception as err:
            _log_error("event_cb(%s)" % _plugin_name(plugin), err)
    return False


def _run_by_priority(registry, args):
    """按优先级降序执行；与 ToolDelta 一致地用 ``*args`` 传参。

    返回 True 表示事件被拦截（例如聊天消息不再上屏）。
    """
    with _lock:
        snapshot = _snapshot(registry)
    return _run_snapshot(snapshot, args)


# 对外公开名
run_by_priority = _run_by_priority


def execute_preload():
    return _run_by_priority(_events["on_preload_cbs"], ())


def execute_active():
    return _run_by_priority(_events["on_active_cbs"], ())


def execute_player_join(player):
    return _run_by_priority(_events["on_player_join_cbs"], (player,))


def execute_player_pre_join(player):
    return _run_by_priority(_events["on_player_pre_join_cbs"], (player,))


def execute_player_leave(player):
    return _run_by_priority(_events["on_player_leave_cbs"], (player,))


def execute_chat(player, msg):
    from .chat import Chat
    evt = Chat(player=player, msg=msg)
    evt.msg_lower = msg.lower() if isinstance(msg, string_types) else ""
    return _run_by_priority(_events["on_chat_cbs"], (evt,))


def execute_death(player, death_type):
    from .internal.types import Death
    return _run_by_priority(
        _events["on_death_cbs"], (Death(player=player, death_type=death_type),))


def execute_attack(origin_player, target_player, weapon_name):
    from .internal.types import Attack
    return _run_by_priority(
        _events["on_attack_cbs"],
        (Attack(origin_player=origin_player, target_player=target_player,
                weapon_name=weapon_name),))


def execute_sleep(player):
    return _run_by_priority(_events["on_sleep_cbs"], (player,))


def execute_weather(weather_type):
    return _run_by_priority(_events["on_weather_cbs"], (weather_type,))


def execute_frame_exit(frame_exit_event):
    return _run_by_priority(_events["on_frame_exit_cbs"], (frame_exit_event,))


def execute_reloaded():
    return _run_by_priority(_events["on_reloaded_cbs"], ())


def execute_broadcast_event(evt, data):
    # 注意：args 必须是元组，传 dict 会被 ``*args`` 展开成键名。
    return _run_by_priority(_events["on_broadcast_cbs"], (evt, data))


def _dispatch_packet(registry, pkt_id, data):
    with _lock:
        specific = registry.get(pkt_id)
        wildcard = registry.get(None)
        if not specific and not wildcard:
            return False
        if not wildcard:
            # 常规路径：只有指定包 ID 的监听器，直接展开，避免每包重建合并表
            snapshot = _snapshot(specific)
        else:
            merged = {}
            for by_priority in (wildcard, specific):
                if not by_priority:
                    continue
                for priority, items in by_priority.items():
                    merged.setdefault(priority, []).extend(items)
            snapshot = _snapshot(merged)
    # 与 ToolDelta 一致：监听器只收到数据包本身，不再包一层 {"id", "data"}
    return _run_snapshot(snapshot, (data,))


def execute_dict_packet_funcs(pkt_id, data):
    return _dispatch_packet(_packet_events["dict_packet_funcs"], pkt_id, data)


def execute_bytes_packet_funcs(pkt_id, data):
    return _dispatch_packet(_packet_events["bytes_packet_funcs"], pkt_id, data)


# 参考实现的 execute_* 末尾都带一个 onerr（出错回调）。这里的实现没有那一层，
# 插件按上游形态调用时会 TypeError；统一包一层「吃掉多余实参 + 交给 onerr」，
# 不改任何事件的派发行为。
def _accept_onerr(fn, nargs):
    def wrapper(*args):
        onerr = None
        if len(args) > nargs:
            onerr = args[nargs]
            args = args[:nargs]
        try:
            return fn(*args)
        except Exception as err:      # noqa: BLE001 —— 上游语义就是把异常交给 onerr
            if callable(onerr):
                onerr(err)
                return None
            raise
    wrapper.__name__ = getattr(fn, "__name__", "wrapper")
    wrapper.__doc__ = getattr(fn, "__doc__", None)
    return wrapper


for _name, _nargs in (
    ("execute_preload", 0), ("execute_active", 0), ("execute_reloaded", 0),
    ("execute_player_join", 1), ("execute_player_pre_join", 1),
    ("execute_player_leave", 1), ("execute_sleep", 1), ("execute_weather", 1),
    ("execute_frame_exit", 1), ("execute_chat", 2), ("execute_death", 2),
    ("execute_broadcast_event", 2), ("execute_attack", 3),
    ("execute_dict_packet_funcs", 2), ("execute_bytes_packet_funcs", 2),
):
    if _name in globals():
        globals()[_name] = _accept_onerr(globals()[_name], _nargs)


def remove_plugin(plugin):
    """移除某插件实例注册的所有回调（热重载 / 卸载时调用）。"""
    target = plugin
    name = _plugin_name(plugin)
    with _lock:
        for registry in _events.values():
            for priority in list(registry.keys()):
                kept = []
                for owner, cb in registry[priority]:
                    if not _matches(owner, target, name):
                        kept.append((owner, cb))
                if kept:
                    registry[priority] = kept
                else:
                    del registry[priority]
        for registry in _packet_events.values():
            for pid in list(registry.keys()):
                by_priority = registry[pid]
                for priority in list(by_priority.keys()):
                    kept = []
                    for owner, cb in by_priority[priority]:
                        if not _matches(owner, target, name):
                            kept.append((owner, cb))
                    if kept:
                        by_priority[priority] = kept
                    else:
                        del by_priority[priority]
                if not by_priority:
                    del registry[pid]


def reload():
    """清空全部注册表（保留注册表对象本身）。"""
    with _lock:
        for registry in _events.values():
            registry.clear()
        for registry in _packet_events.values():
            registry.clear()


reset_all = reload


# ---- ToolDelta 风格注册表对象 ----
# 真实 ToolDelta 把这些名字直接暴露成 ``dict[priority, [(plugin, cb)]]``；
# ``reload()`` 是原地 clear，因此这里可以直接暴露同一个字典对象。
on_preload_cbs = _events["on_preload_cbs"]
on_active_cbs = _events["on_active_cbs"]
on_player_join_cbs = _events["on_player_join_cbs"]
on_player_pre_join_cbs = _events["on_player_pre_join_cbs"]
on_player_leave_cbs = _events["on_player_leave_cbs"]
on_chat_cbs = _events["on_chat_cbs"]
on_death_cbs = _events["on_death_cbs"]
on_attack_cbs = _events["on_attack_cbs"]
on_sleep_cbs = _events["on_sleep_cbs"]
on_weather_cbs = _events["on_weather_cbs"]
on_frame_exit_cbs = _events["on_frame_exit_cbs"]
on_reloaded_cbs = _events["on_reloaded_cbs"]
broadcast_listener = _events["on_broadcast_cbs"]

_UNSET = object()


dict_packet_funcs = _packet_events["dict_packet_funcs"]
bytes_packet_funcs = _packet_events["bytes_packet_funcs"]
