# -*- coding: utf-8 -*-
"""ToolDelta 兼容层引导。

职责：
1. 在 ``sys.meta_path`` 安装只拦截 ``tooldelta.*`` 的 finder，把
   :mod:`python_compat.tooldelta` 下的模块挂到宿主 C 扩展 ``tooldelta`` 命名空间；
2. 向 C 扩展模块注入市场插件使用的顶层符号；
3. 把 Vector ``engine`` 事件桥接到 ToolDelta 事件注册表；
4. 提供插件加载 / 卸载 / 重载时由 C++ 调用的生命周期钩子。
"""

import importlib.abc
import importlib.machinery
import importlib.util
import os
import sys
import threading
import time

_PKG_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "tooldelta")
_FINDER_NAME = "python_compat.tooldelta.finder"

_installed = False
_lock = threading.RLock()

# 生命周期状态
_preload_done = False
_active_done = False
_spawn_seen = False
_exit_notified = False
_bound_dict_packets = set()
_bound_bytes_packets = set()
# 按包 ID 记住已注册的 dispatcher 对象：engine.unregister_protocol_event 必须拿到
# 「同一个回调对象」才能精确摘除。旧实现只丢 packet id，热重载后旧 dispatcher
# 仍挂在活动连接上，同一插件会被重复派发。
_bound_dict_callbacks = {}
_bound_bytes_callbacks = {}
# 插件导入时由本兼容层实际插入 sys.path 的目录（name -> [path, ...]）。
# 只记录「原本不在 sys.path」的项，卸载时据此回收，避免模块搜索路径越堆越长。
_bound_plugin_paths = {}

# 聊天等待：原生实现位于 NeoLib（NeoOfferChatToWaiter / NeoWaitPlayerChat）。
# 兼容层 on_text 在派发 ListenChat 前先调用原生 chat_offer，消息被 waitMsg 取走时
# 跳过插件聊天回调（ConsumeChat 语义）。下面的 Python 队列只在离线 / 旧宿主
# （缺少 chat_offer）时作为回退：每条聊天只交给一个等待者，同一玩家只保留一个
# 等待者，避免旧菜单继续消费 q 之后的数字/命令。
_chat_cond = threading.Condition()
_chat_seq = 0
_chat_latest = {}              # 玩家名 -> (seq, message)
_chat_waiters = []             # [{"name": 玩家名或"", "message": None}]


# ---------------------------------------------------------------------------
# tooldelta.* 子模块 finder
# ---------------------------------------------------------------------------
class _TooldeltaSubmoduleFinder(importlib.abc.MetaPathFinder):
    """只接管 ``tooldelta.<sub>``，把物理文件映射到兼容层目录。"""

    _name = _FINDER_NAME

    def find_spec(self, fullname, path=None, target=None):
        prefix = "tooldelta."
        if not fullname.startswith(prefix):
            return None
        rel = fullname[len(prefix):]
        if not rel:
            return None
        base = os.path.join(_PKG_DIR, *rel.split("."))
        if os.path.isdir(base):
            init = os.path.join(base, "__init__.py")
            if os.path.isfile(init):
                return importlib.util.spec_from_file_location(
                    fullname, init, submodule_search_locations=[base])
            return None
        file_path = base + ".py"
        if os.path.isfile(file_path):
            return importlib.util.spec_from_file_location(fullname, file_path)
        return None


def _install_finder():
    for finder in sys.meta_path:
        if getattr(finder, "_name", "") == _FINDER_NAME:
            return
    sys.meta_path.insert(0, _TooldeltaSubmoduleFinder())


# ---------------------------------------------------------------------------
# 顶层符号注入
# ---------------------------------------------------------------------------
def _native_module():
    return sys.modules.get("tooldelta")


def _hydrate_native():
    native = _native_module()
    if native is None:
        sys.stderr.write("[python_compat] 宿主未注册 tooldelta 模块\n")
        return False

    # 让 C 扩展模块具备「包」的形态，子模块导入才会进入 meta_path
    try:
        if not getattr(native, "__path__", None):
            native.__path__ = [_PKG_DIR]
        if not getattr(native, "__package__", None):
            native.__package__ = "tooldelta"
    except Exception as err:
        sys.stderr.write("[python_compat] 设置 tooldelta.__path__ 失败: %s\n" % err)

    from tooldelta import frame as frame_mod
    from tooldelta import config as cfg_mod
    from tooldelta import game_ctrl as game_ctrl_mod
    from tooldelta import game_utils as game_utils_mod
    from tooldelta import fmts as fmts_mod
    from tooldelta import constants as constants_mod
    from tooldelta import player as player_mod
    from tooldelta import chat as chat_mod
    from tooldelta import utils as utils_mod
    from tooldelta import version as version_mod
    from tooldelta.internal import types as internal_types

    exports = {
        # 插件基类 / 框架
        "Plugin": frame_mod.Plugin,
        "ToolDelta": frame_mod.ToolDelta,
        "Frame": frame_mod.Frame,
        "plugin_entry": frame_mod.plugin_entry,
        "get_frame": frame_mod.get_frame,
        "set_frame": frame_mod.set_frame,
        # 类型
        "Player": player_mod.Player,
        "PlayerList": player_mod.PlayerList,
        "Chat": chat_mod.Chat,
        "GameCtrl": game_ctrl_mod.GameCtrl,
        "Abilities": player_mod.Abilities,
        "QueriedInventory": player_mod.QueriedInventory,
        "QueriedInventoryItem": player_mod.QueriedInventoryItem,
        "QueriedInventoryItemEnchant": player_mod.QueriedInventoryItemEnchant,
        "FrameExit": internal_types.FrameExit,
        "InternalBroadcast": internal_types.InternalBroadcast,
        "Death": internal_types.Death,
        "Attack": internal_types.Attack,
        "UnreadyPlayer": internal_types.UnreadyPlayer,
        "CommandOutputMessage": internal_types.CommandOutputMessage,
        # 模块 / 实例
        "cfg": cfg_mod,
        "Config": cfg_mod,
        "fmts": fmts_mod.fmts,
        "Print": fmts_mod.fmts,
        "game_utils": game_utils_mod,
        "utils": utils_mod,
        "Utils": utils_mod,
        "constants": constants_mod,
        "game_ctrl": game_ctrl_mod.game_ctrl,
        "TYPE_CHECKING": False,
        "plugin_market": None,
        # 参考实现 __init__ 的其余顶层出口：插件按 `from tooldelta import ...` 取用
        "Builtins": utils_mod,
        "version": version_mod,
        "get_tool_delta_version": version_mod.get_tool_delta_version,
        "check_tooldelta_version": version_mod.check_tooldelta_version,
    }

    for key, value in exports.items():
        if value is None and key == "plugin_market":
            continue
        try:
            setattr(native, key, value)
        except Exception as err:
            sys.stderr.write("[python_compat] 注入 %s 失败: %s\n" % (key, err))

    # 把 C 扩展能力接到 GameCtrl 实例上
    try:
        game_ctrl_mod.game_ctrl.setup(native)
    except Exception as err:
        sys.stderr.write("[python_compat] GameCtrl 接线失败: %s\n" % err)

    # GameUtils 同样要接线，否则 waitMsg / is_op / getScore 等全部退化为默认值
    # （表现：player.input() 永远超时、OP 判定永远为 False）
    try:
        game_utils_mod.utils.setup(native)
    except Exception as err:
        sys.stderr.write("[python_compat] GameUtils 接线失败: %s\n" % err)

    # waitMsg 改走兼容层自己的聊天记录：原生队列会残留历史消息，
    # 导致 caller.input() 立刻拿到旧文本而非等待玩家下一条输入。
    try:
        game_utils_mod.utils.set_chat_source(_wait_player_chat)
    except Exception as err:
        sys.stderr.write("[python_compat] 聊天等待接线失败: %s\n" % err)

    # utils 包上与市场插件对齐的别名
    _patch_utils(utils_mod, fmts_mod, cfg_mod)

    # plugin_market 是可选子包
    try:
        from tooldelta import plugin_market as plugin_market_mod
        setattr(native, "plugin_market", plugin_market_mod)
    except Exception:
        pass
    return True


def _patch_utils(utils_mod, fmts_mod, cfg_mod):
    aliases = {
        "Print": fmts_mod.fmts,
        "print_inf": fmts_mod.fmts.print_inf,
        "print_err": fmts_mod.fmts.print_err,
        "print_war": fmts_mod.fmts.print_war,
        "print_suc": fmts_mod.fmts.print_suc,
        "cfg": cfg_mod,
        "Config": cfg_mod,
    }
    for key, value in aliases.items():
        if not hasattr(utils_mod, key):
            try:
                setattr(utils_mod, key, value)
            except Exception:
                pass

    if not hasattr(utils_mod, "TMPJson"):
        try:
            from tooldelta.utils import tempjson
            utils_mod.TMPJson = tempjson
        except Exception:
            pass
    if not hasattr(utils_mod, "timer_event"):
        try:
            from tooldelta.utils.timer_events import timer_event
            utils_mod.timer_event = timer_event
        except Exception:
            pass
    if not hasattr(utils_mod, "safe_json_load"):
        try:
            from tooldelta.utils import safe_json
            utils_mod.safe_json_load = safe_json.safe_json_load
            utils_mod.safe_json_dump = safe_json.safe_json_dump
        except Exception:
            pass


# ---------------------------------------------------------------------------
# engine 事件桥
# ---------------------------------------------------------------------------
def _register(name, callback):
    try:
        import engine
    except Exception:
        return False
    fn = getattr(engine, "register", None)
    if fn is None:
        return False
    try:
        fn(callback, name)
        return True
    except Exception:
        return False


def _native_chat_api():
    """宿主原生聊天 API ``(chat_offer, waitMsg)``；离线 / 旧宿主返回 None。

    原生实现在 NeoLib：``NeoOfferChatToWaiter`` / ``NeoWaitPlayerChat``。
    两个函数都存在时才走原生，避免新兼容层配旧 exe 时把消息投递到错误队列。
    """
    from tooldelta._runtime import native_module
    mod = native_module()
    if mod is None:
        return None
    offer = getattr(mod, "chat_offer", None)
    wait = getattr(mod, "waitMsg", None)
    if offer is None or wait is None:
        return None
    return offer, wait


def _record_chat(player_name, message):
    """记录一条玩家聊天；返回 True 表示已被某个 waitMsg 消费。

    优先调用宿主原生 ``chat_offer``（NeoLib 等待者队列），离线 / 旧宿主回退到
    本文件的 Python 队列。ConsumeChat 语义：被 waitMsg 取走的消息不再派发
    ListenChat，菜单等待期间再发命令不会重复唤出菜单。
    """
    name = str(player_name)
    text = str(message)
    api = _native_chat_api()
    if api is not None:
        try:
            return bool(api[0](name, text))
        except Exception:
            pass
    return _record_chat_py(name, text)


def _record_chat_py(name, text):
    """Python 回退实现（离线 / 旧宿主）：每条聊天只交给最早的一个等待者。"""
    global _chat_seq
    with _chat_cond:
        _chat_seq += 1
        _chat_latest[name] = (_chat_seq, text)
        target = None
        # 先找指定该玩家的最早等待者，再退回到「任意玩家」等待者
        for waiter in _chat_waiters:
            if waiter["name"] == name:
                target = waiter
                break
        if target is None:
            for waiter in _chat_waiters:
                if waiter["name"] == "":
                    target = waiter
                    break
        if target is None:
            return False
        target["message"] = text
        try:
            _chat_waiters.remove(target)
        except ValueError:
            pass
        _chat_cond.notify_all()
        return True


def _wait_player_chat(player_name, timeout=30):
    """等待该玩家在调用之后的下一条聊天；None / "" 表示任意玩家。

    优先调用宿主原生 ``waitMsg``（NeoLib 等待者队列：同一玩家新等待者作废旧
    等待者），离线 / 旧宿主回退 Python 队列。
    """
    name = getattr(player_name, "name", player_name)
    name = "" if name is None else str(name)
    try:
        timeout = float(timeout)
    except (TypeError, ValueError):
        timeout = 30.0
    if timeout <= 0:
        return None
    api = _native_chat_api()
    if api is not None:
        try:
            return api[1](name or None, timeout)
        except Exception:
            pass
    return _wait_player_chat_py(name, timeout)


def _wait_player_chat_py(name, timeout):
    """Python 回退实现（离线 / 旧宿主）：同一玩家只保留一个等待者。"""
    waiter = {"name": name, "message": None, "cancelled": False}
    with _chat_cond:
        if name:
            stale = [w for w in _chat_waiters if w["name"] == name]
            for old in stale:
                old["cancelled"] = True
                try:
                    _chat_waiters.remove(old)
                except ValueError:
                    pass
            if stale:
                _chat_cond.notify_all()
        _chat_waiters.append(waiter)
        deadline = time.monotonic() + timeout
        while waiter["message"] is None and not waiter["cancelled"]:
            remain = deadline - time.monotonic()
            if remain <= 0:
                break
            _chat_cond.wait(remain)
        cancelled = waiter["cancelled"]
        try:
            _chat_waiters.remove(waiter)
        except ValueError:
            pass
        if cancelled or waiter["message"] is None:
            return None
        return waiter["message"]


def _on_text(args):
    """engine.on_text: [source, message, type, parameters]。"""
    try:
        source = args[0]
        message = args[1]
        msg_type = int(args[2])
    except Exception:
        return
    if msg_type != 1:
        return
    # 先记录再派发：本消息写入后，插件处理期间调用 waitMsg 的起始序号
    # 已经包含它，只会匹配之后到达的新消息。
    consumed = _record_chat(source, message)
    # 玩家已经能发言，说明插件一定装载完；若 on_inject 还没派发就现在补上，
    # 否则插件注册的聊天栏菜单/控制台命令会一直缺失。
    _ensure_lifecycle()
    # 该消息已被某个 waitMsg（菜单输入）取走，不能再派发到 ListenChat，
    # 否则菜单还开着时再发 .help 会额外唤出一个新菜单。
    if consumed:
        return
    from tooldelta import player as player_mod
    from tooldelta import event_cbs
    try:
        chat_player = player_mod.Player(name=str(source))
    except Exception:
        return
    event_cbs.execute_chat(chat_player, str(message))


def _entry_to_player(entry):
    from tooldelta import player as player_mod
    if not isinstance(entry, dict):
        return None
    name = entry.get("username", "")
    if not name:
        return None
    return player_mod.Player(
        name=name,
        uuid=entry.get("uuid", ""),
        xuid=entry.get("xuid", ""),
        unique_id=entry.get("entity_unique_id", 0),
        build_platform=entry.get("build_platform", 0),
    )


def _on_player_list(arg):
    """engine.on_player_list: {"action": "add"/"remove", "entries": [...]}。"""
    from tooldelta import event_cbs
    from tooldelta import player as player_mod
    if not isinstance(arg, dict):
        return
    _ensure_lifecycle()
    action = arg.get("action", "add")
    entries = arg.get("entries") or []
    for entry in entries:
        chat_player = _entry_to_player(entry)
        if chat_player is None:
            continue
        if action == "remove":
            event_cbs.execute_player_leave(chat_player)
        else:
            event_cbs.execute_player_pre_join(chat_player)
            event_cbs.execute_player_join(chat_player)
    try:
        player_mod.get_player_list().refresh()
    except Exception:
        pass


def _lifecycle_diag(tag):
    """把生命周期状态打到控制台，便于定位插件 on_inject 未执行的问题。"""
    try:
        from tooldelta import frame as frame_mod
        names = sorted(frame_mod._plugins.keys())
        events = frame_mod.event_cbs._events
        active_cbs = sum(len(v) for v in events.get("on_active_cbs", {}).values())
        preload_cbs = sum(len(v) for v in events.get("on_preload_cbs", {}).values())
    except Exception as err:
        sys.stderr.write("[compat] %s diag failed: %s\n" % (tag, err))
        return
    sys.stderr.write(
        "[compat] %s: plugins=%d preload=%s active=%s spawn=%s "
        "preload_cbs=%d active_cbs=%d\n"
        % (tag, len(names), _preload_done, _active_done, _spawn_seen,
           preload_cbs, active_cbs))


def _ensure_lifecycle():
    """兜底：插件已注册但生命周期事件没走到时，补发 preload / active。

    进服事件（PlayStatus/StartGame）与插件装载的先后顺序在不同服务端上并不
    固定；只要有插件实例存在，就保证 on_def 与 on_inject 至少各执行一次。
    """
    global _preload_done, _active_done
    try:
        from tooldelta import frame as frame_mod
        if not frame_mod._plugins:
            return
    except Exception:
        return
    from tooldelta import event_cbs
    changed = False
    if not _preload_done:
        _preload_done = True
        event_cbs.execute_preload()
        changed = True
    if not _active_done:
        _active_done = True
        event_cbs.execute_active()
        changed = True
    # 只在真的补发了生命周期事件时打一行诊断：本函数每条聊天都会调用，
    # 无条件打印会把控制台刷成 [compat] ensure: ... 的复读机。
    if changed:
        _lifecycle_diag("ensure")


def _on_play_status(status):
    """PlayStatus=PlayerSpawn(3) 表示已进入世界，此时派发 on_active。"""
    global _active_done, _spawn_seen
    try:
        if int(status) != 3:
            return
    except Exception:
        return
    # PlayStatus(3 PlayerSpawn) 早于 ClientStartGame（插件装载）到达，
    # 此时 on_active 注册表还是空的。先记下已进服，等 ModEventStartUp 补发。
    _spawn_seen = True
    if _active_done or not _preload_done:
        _lifecycle_diag("PlayStatus3")
        return
    _active_done = True
    from tooldelta import event_cbs
    event_cbs.execute_active()
    _lifecycle_diag("PlayStatus3")


def _on_disconnect(reason):
    global _active_done, _preload_done, _spawn_seen, _exit_notified
    # 断线后下一次进服会重新装载插件，生命周期要重新走一遍
    _active_done = False
    _preload_done = False
    _spawn_seen = False
    if _exit_notified:
        return
    _exit_notified = True
    from tooldelta import event_cbs
    from tooldelta.internal.types import FrameExit
    try:
        event_cbs.execute_frame_exit(FrameExit(0, str(reason)))
    except Exception:
        pass


def _on_mod_startup(_arg=None):
    """插件全部装载完成后触发：首次执行 preload，重载时执行 reloaded。"""
    global _preload_done, _active_done
    from tooldelta import event_cbs
    try:
        from tooldelta.utils import timer_events
        timer_events.start()
    except Exception:
        pass
    _sync_packet_listeners()
    if not _preload_done:
        _preload_done = True
        event_cbs.execute_preload()
    else:
        event_cbs.execute_reloaded()
    # 插件装载与进服事件的先后不固定：ModEventStartUp 由 C++ 在
    # LoadAllPlugins()/StartWatch() 之后触发，此刻机器人已在世界内，
    # 无条件补派 on_inject（_active_done 去重），避免插件错过进服后的玩家事件。
    if not _active_done:
        _active_done = True
        event_cbs.execute_active()
    # on_inject 里可能新增 ListenPacket 注册，这里再同步一次
    _sync_packet_listeners()
    _lifecycle_diag("ModEventStartUp")


def _sync_packet_listeners():
    """把 ToolDelta 的 ListenPacket / ListenBytesPacket 注册到 engine。"""
    from tooldelta import event_cbs
    try:
        import engine
    except Exception:
        return

    dict_ids = event_cbs.packet_ids("dict_packet_funcs")
    for pid in dict_ids:
        if pid in _bound_dict_packets:
            continue
        callback = _make_dict_dispatcher(pid)
        try:
            engine.register_structured_protocol_event(pid, callback, False, 0)
            _bound_dict_packets.add(pid)
            # 保存 dispatcher 对象本身，卸载/重载时才能按身份从活连接精确摘除
            _bound_dict_callbacks[pid] = callback
        except Exception:
            pass

    bytes_ids = event_cbs.packet_ids("bytes_packet_funcs")
    for pid in bytes_ids:
        if pid in _bound_bytes_packets:
            continue
        callback = _make_bytes_dispatcher(pid)
        try:
            engine.register_protocol_event(pid, callback, False, 0)
            _bound_bytes_packets.add(pid)
            # 同 dict 分支：留住对象引用供 unregister_protocol_event 精确注销
            _bound_bytes_callbacks[pid] = callback
        except Exception:
            pass


def _make_dict_dispatcher(pid):
    def _dispatch(event):
        from tooldelta import event_cbs
        from tooldelta import packet_compat
        data = packet_compat.translate(pid, event)
        if data is None:
            return
        event_cbs.execute_dict_packet_funcs(pid, data)
    return _dispatch


def _make_bytes_dispatcher(pid):
    def _dispatch(payload):
        from tooldelta import event_cbs
        from tooldelta.mc_bytes_packet.pool import bytes_packet_by_id
        try:
            packet = bytes_packet_by_id(pid)
            packet.decode(payload)
        except Exception:
            return
        event_cbs.execute_bytes_packet_funcs(pid, packet)
    return _dispatch


def _register_engine_bridge():
    _register("on_text", _on_text)
    _register("on_player_list", _on_player_list)
    if not _register("on_play_status", _on_play_status):
        sys.stderr.write("[compat] 注册 on_play_status 失败（进服状态不可用）\n")
    _register("on_disconnect", _on_disconnect)
    _register("ModEventStartUp", _on_mod_startup)
    _sync_packet_listeners()


# ---------------------------------------------------------------------------
# 生命周期（由 C++ PluginManager 调用）
# ---------------------------------------------------------------------------
def on_plugin_loading(name, plugin_root=""):
    """插件导入前：登记数据目录、把插件目录加入 sys.path。"""
    from . import deps
    deps.fix_sys_executable()
    deps.ensure_site_packages()
    deps.set_current_plugin(name)
    root = str(plugin_root or "")
    # 只记录「本次实际插入」的路径：原本就在 sys.path 的共享目录不能记，
    # 否则插件卸载时会把它从别的插件/宿主正在用的搜索路径里删掉。
    added = []
    if root and os.path.isdir(root) and root not in sys.path:
        sys.path.insert(0, root)
        added.append(root)
    libs = os.path.join(root, "libs") if root else ""
    if libs and os.path.isdir(libs) and libs not in sys.path:
        sys.path.insert(0, libs)
        added.append(libs)
    if added:
        _bound_plugin_paths[name] = added
    from tooldelta import frame as frame_mod
    frame_mod.set_current_plugin_name(name)


def on_plugin_loaded(name):
    """插件导入完成：补注册它声明的协议包监听。"""
    _sync_packet_listeners()


def on_plugin_unloaded(name):
    """插件卸载 / 重载前：清理它登记的回调与实例。"""
    from tooldelta import event_cbs
    from tooldelta import frame as frame_mod
    try:
        event_cbs.remove_plugin(name)
    except Exception:
        pass
    try:
        frame_mod.remove_plugin(name)
    except Exception:
        pass
    # 已无剩余监听的包 ID 必须从**活动连接**上按回调对象摘除：只 discard packet id
    # 会让旧 dispatcher 一直挂在 ConnectInstance 上，热重载后同一包被派发两次。
    try:
        import engine as _eng
    except Exception:
        _eng = None
    for pid in list(_bound_dict_packets):
        if not event_cbs.has_packet_cb("dict_packet_funcs", pid):
            cb = _bound_dict_callbacks.pop(pid, None)
            if _eng is not None and cb is not None:
                try:
                    _eng.unregister_protocol_event(pid, cb)
                except Exception:
                    pass
            _bound_dict_packets.discard(pid)
    for pid in list(_bound_bytes_packets):
        if not event_cbs.has_packet_cb("bytes_packet_funcs", pid):
            cb = _bound_bytes_callbacks.pop(pid, None)
            if _eng is not None and cb is not None:
                try:
                    _eng.unregister_protocol_event(pid, cb)
                except Exception:
                    pass
            _bound_bytes_packets.discard(pid)
    # 回收本插件插入过的 sys.path 项：只删自己记录过的路径，逐个 remove 直到
    # 不再出现（兼容插件自身又重复插入同一路径的情况），避免路径泄漏给后续插件。
    for p in _bound_plugin_paths.pop(name, []):
        while p in sys.path:
            try:
                sys.path.remove(p)
            except ValueError:
                break


def reset_all():
    """全量重载：清空事件表与插件实例注册。"""
    global _preload_done, _active_done, _spawn_seen, _exit_notified
    from tooldelta import event_cbs
    from tooldelta import frame as frame_mod
    # 必须在 event_cbs.reload() 之前注销：reload 会清空注册表，之后就再也拿不到
    # dispatcher 对象，活连接上的旧回调将永久残留（重载一次，派发次数翻一倍）。
    try:
        import engine as _eng
    except Exception:
        _eng = None
    if _eng is not None:
        for pid, cb in list(_bound_dict_callbacks.items()):
            try:
                _eng.unregister_protocol_event(pid, cb)
            except Exception:
                pass
        for pid, cb in list(_bound_bytes_callbacks.items()):
            try:
                _eng.unregister_protocol_event(pid, cb)
            except Exception:
                pass
    _bound_dict_callbacks.clear()
    _bound_bytes_callbacks.clear()
    # 全量重载会重新装载所有插件，这里先回收全部登记过的搜索路径，避免重复叠加。
    for paths in _bound_plugin_paths.values():
        for p in paths:
            while p in sys.path:
                try:
                    sys.path.remove(p)
                except ValueError:
                    break
    _bound_plugin_paths.clear()

    # 全量重载会替换所有插件；旧菜单的聊天等待者必须作废，
    # 否则新插件的 input() 可能消费旧菜单的后续输入。
    with _chat_cond:
        _chat_waiters.clear()
        _chat_latest.clear()

    event_cbs.reload()
    frame_mod.reset_plugins()
    from tooldelta import pip_api
    pip_api.register()
    _preload_done = False
    _active_done = False
    _spawn_seen = False
    _exit_notified = False
    _bound_dict_packets.clear()
    _bound_bytes_packets.clear()


def on_all_plugins_loaded():
    """兼容入口：C++ 可在 LoadAllPlugins 结束后直接调用。"""
    _on_mod_startup(None)


# ---------------------------------------------------------------------------
# 安装入口
# ---------------------------------------------------------------------------
def install():
    """安装兼容层（幂等）。返回是否成功接管 ``tooldelta`` 命名空间。"""
    global _installed
    with _lock:
        if _installed:
            return True
        _install_finder()
        if not _hydrate_native():
            return False
        from . import deps
        deps.install()
        from tooldelta import pip_api
        pip_api.register()
        _register_engine_bridge()
        _installed = True
        return True


def is_installed():
    return _installed
