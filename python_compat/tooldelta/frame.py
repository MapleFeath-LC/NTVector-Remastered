# -*- coding: utf-8 -*-
"""插件基类与框架对象（对齐 ToolDelta ``tooldelta.frame``）。

与旧 ``tooldelta_framework`` 的关键差异：

* ``plugin_entry`` 是可调用的工厂 / 装饰器，返回插件实例；
* ``Listen*`` 是**实例方法**，把 ``(插件实例, 回调)`` 登记到事件表；
* ``Frame`` 是真实可用的门面对象，向插件暴露 game_ctrl / 玩家表 / 事件；
* ``Plugin.data_path`` 是 ``pathlib.Path``（市场插件使用 ``/`` 拼接）。
"""

import os
import pathlib
import sys

from . import config as cfg
from . import event_cbs
from ._runtime import engine_module
from .chat import Chat
from .constants import TOOLDELTA_PLUGIN_DATA_DIR
from .fmts import fmts
from .game_ctrl import GameCtrl, game_ctrl
from .game_utils import utils as game_utils
from .player import Player, get_player_list


# ---------------------------------------------------------------------------
# 插件注册表
# ---------------------------------------------------------------------------
_plugins = {}
_api_plugins = {}
_module_plugins = {}          # Python 模块名（= 插件目录名）-> 实例，供卸载/重载定位
_current_plugin_name = ""


def current_plugin_name():
    return _current_plugin_name


def set_current_plugin_name(name):
    global _current_plugin_name
    _current_plugin_name = name or ""


def all_plugins():
    return dict(_plugins)


def get_plugin(name):
    return _plugins.get(name)


def reset_plugins():
    _plugins.clear()
    _api_plugins.clear()
    _module_plugins.clear()


def _version_tuple(value):
    if isinstance(value, (tuple, list)):
        return tuple(int(x) for x in value)
    if isinstance(value, str):
        parts = []
        for item in value.replace("-", ".").split("."):
            try:
                parts.append(int(item))
            except ValueError:
                parts.append(0)
        return tuple(parts)
    return (0, 0, 1)


def _get_plugin_api(api_name, version=None, force=True):
    """按 ToolDelta 语义取插件 API：缺失且 force=True 才抛异常。"""
    from .plugin_load.exceptions import (
        PluginAPINotFoundError,
        PluginAPIVersionError,
    )
    entry = _api_plugins.get(api_name)
    if entry is None:
        if force:
            raise PluginAPINotFoundError(api_name)
        return None
    owner_version, owner = entry
    if version is not None and _version_tuple(owner_version) < _version_tuple(version):
        raise PluginAPIVersionError(api_name, version, owner_version)
    return owner


def remove_plugin(name):
    """移除单个插件实例及其 API 映射（热重载 / 卸载）。

    ``name`` 既可以是插件目录 / 模块名（C++ 侧传入），也可以是插件实例
    或插件类里的 ``name`` 属性。
    """
    instance = None
    if isinstance(name, Plugin):
        instance = name
    else:
        key = str(name or "")
        instance = _plugins.get(key)
        if instance is None and key in _module_plugins:
            instance = _module_plugins.get(key)
    if instance is None:
        return None

    plugin_name = getattr(instance, "name", "")
    module_name = getattr(type(instance), "__module__", "")
    if plugin_name:
        _plugins.pop(plugin_name, None)
    if module_name:
        _module_plugins.pop(module_name, None)
    _remove_data_path(module_name or plugin_name)
    for api in list(_api_plugins.keys()):
        owner = _api_plugins[api][1]
        if owner is instance:
            _api_plugins.pop(api, None)
    return instance


def _make_data_path(name):
    root = pathlib.Path(TOOLDELTA_PLUGIN_DATA_DIR) / str(name)
    try:
        root.mkdir(parents=True, exist_ok=True)
    except OSError:
        pass
    text = str(root)
    # 追加到末尾而不是插到 0 位：插件数据目录是可写目录，插到首位会让
    # 插件投放的同名模块（json.py / random.py 等）劫持全进程导入。
    if text not in sys.path:
        sys.path.append(text)
    return root


def _remove_data_path(name):
    """卸载插件时回收 ``_make_data_path`` 追加的 sys.path 条目。"""
    if not name:
        return
    text = str(pathlib.Path(TOOLDELTA_PLUGIN_DATA_DIR) / str(name))
    while text in sys.path:
        try:
            sys.path.remove(text)
        except ValueError:
            break


class Plugin(object):
    """经典插件基类。"""

    name = ""
    version = (0, 0, 1)
    author = ""
    description = ""

    def __init__(self, frame):
        self.frame = frame
        self.game_ctrl = frame.get_game_control() if frame is not None else game_ctrl
        self.utils = game_utils
        self.player = Player(getattr(self.game_ctrl, "bot_name", "") or "")
        self.chat = Chat(self.player)
        self.print = fmts.print_inf
        self.print_inf = fmts.print_inf
        self.print_err = fmts.print_err
        self.print_war = fmts.print_war
        self.print_suc = fmts.print_suc
        self.print_warn = fmts.print_war
        self.cfg = cfg
        plugin_name = getattr(type(self), "name", "") or _current_plugin_name
        if not plugin_name:
            plugin_name = type(self).__name__
        self.name = plugin_name
        self.data_path = _make_data_path(plugin_name)

    def make_data_path(self):
        """（重新）创建插件数据目录并返回 ``pathlib.Path``。"""
        self.data_path = _make_data_path(self.name)
        return self.data_path

    def format_data_path(self, *paths):
        """把插件数据目录与子路径拼接成字符串（市场插件常用）。"""
        target = pathlib.Path(self.data_path)
        for item in paths:
            target = target / str(item)
        return str(target)

    # ---- 生命周期/事件监听 ----
    def ListenPreload(self, cb, priority=0):
        event_cbs.add_cb("on_preload_cbs", self, cb, priority)
        return cb

    def ListenActive(self, cb, priority=0):
        event_cbs.add_cb("on_active_cbs", self, cb, priority)
        return cb

    def ListenFrameExit(self, cb, priority=0):
        event_cbs.add_cb("on_frame_exit_cbs", self, cb, priority)
        return cb

    def ListenPlayerJoin(self, cb, priority=0):
        event_cbs.add_cb("on_player_join_cbs", self, cb, priority)
        return cb

    def ListenPlayerPreJoin(self, cb, priority=0):
        event_cbs.add_cb("on_player_pre_join_cbs", self, cb, priority)
        return cb

    def ListenPlayerLeave(self, cb, priority=0):
        event_cbs.add_cb("on_player_leave_cbs", self, cb, priority)
        return cb

    def ListenDeath(self, cb, priority=0):
        event_cbs.add_cb("on_death_cbs", self, cb, priority)
        return cb

    def ListenAttack(self, cb, priority=0):
        event_cbs.add_cb("on_attack_cbs", self, cb, priority)
        return cb

    def ListenSleep(self, cb, priority=0):
        event_cbs.add_cb("on_sleep_cbs", self, cb, priority)
        return cb

    def ListenWeather(self, cb, priority=0):
        event_cbs.add_cb("on_weather_cbs", self, cb, priority)
        return cb

    def ListenChat(self, cb, priority=0):
        event_cbs.add_cb("on_chat_cbs", self, cb, priority)
        return cb

    def ListenMessage(self, cb, priority=0):
        """聊天消息监听（兼容旧名）。"""
        return self.ListenChat(cb, priority)

    def ListenCommand(self, cmd_name, cb, priority=0):
        """聊天命令监听：``聊天内容`` 等于命令名时触发。"""
        names = cmd_name if isinstance(cmd_name, (list, tuple, set)) else [cmd_name]

        def _on_chat(chat):
            text = (getattr(chat, "msg", "") or "").strip()
            if text.startswith("/"):
                text = text[1:]
            head = text.split(" ", 1)[0]
            for name in names:
                if head == name:
                    return cb(chat)
            return None

        event_cbs.add_cb("on_chat_cbs", self, _on_chat, priority)
        return cb

    def ListenPacket(self, packet_id, cb, priority=0):
        event_cbs.add_packet_cb("dict_packet_funcs", packet_id, self, cb, priority)
        return cb

    def ListenBytesPacket(self, packet_id, cb, priority=0):
        event_cbs.add_packet_cb("bytes_packet_funcs", packet_id, self, cb, priority)
        return cb

    def ListenInternalBroadcast(self, event_name, cb, priority=0):
        # ``execute_broadcast_event`` 按 ``(事件名, 数据)`` 两个位置参数派发，
        # 这里的包装回调必须同签名，否则每次广播都会 TypeError。
        def _on_broadcast(evt, data=None):
            name = evt.get("event") if isinstance(evt, dict) else evt
            if name == event_name:
                if isinstance(evt, dict) and data is None:
                    data = evt.get("data")
                return cb(data)
            return None

        event_cbs.add_cb("on_broadcast_cbs", self, _on_broadcast, priority)
        return cb

    # ---- 配置 ----
    def get_config_and_version(self, template, default_cfg):
        return cfg.get_plugin_config_and_version(
            self.name, template, default_cfg, self.version)

    get_plugin_config_and_version = get_config_and_version

    # ---- 插件 API ----
    def GetPluginAPI(self, api_name, min_version=None, force=True):
        return _get_plugin_api(api_name, min_version, force)

    def get_plugin_api(self, api_name, min_version=None, force=True):
        return self.GetPluginAPI(api_name, min_version, force)

    def BrocastEvent(self, event_name, data=None):
        if self.frame is not None:
            return self.frame.plugin_group.brocast_event(event_name, data)
        return None

    broadcast_event = BrocastEvent


class _PluginGroup(object):
    """插件组：API 查找与事件广播。"""

    def __init__(self, frame):
        self.frame = frame
        self.loaded_plugin_ids = _api_plugins

    def get_plugin_api(self, api_name, min_version=None, force=True):
        return _get_plugin_api(api_name, min_version, force)

    def execute_preload(self):
        return event_cbs.execute_preload()

    def execute_init(self):
        return event_cbs.execute_active()

    def execute_reloaded(self):
        return event_cbs.execute_reloaded()

    def execute_frame_exit(self, event):
        return event_cbs.execute_frame_exit(event)

    def execute_player_join(self, player):
        return event_cbs.execute_player_join(player)

    def execute_player_pre_join(self, player):
        return event_cbs.execute_player_pre_join(player)

    def execute_player_leave(self, player):
        return event_cbs.execute_player_leave(player)

    def execute_chat(self, player, msg):
        return event_cbs.execute_chat(player, msg)

    def execute_death(self, player, death_type):
        return event_cbs.execute_death(player, death_type)

    def execute_attack(self, origin, target, weapon):
        return event_cbs.execute_attack(origin, target, weapon)

    def execute_sleep(self, player):
        return event_cbs.execute_sleep(player)

    def execute_weather(self, weather):
        return event_cbs.execute_weather(weather)

    def brocast_event(self, event_name, data=None):
        return event_cbs.execute_broadcast_event(event_name, data)

    broadcast_event = brocast_event

    def handle_dict_packets(self, pkt_id, data):
        return event_cbs.execute_dict_packet_funcs(pkt_id, data)

    def handle_bytes_packets(self, pkt_id, data):
        return event_cbs.execute_bytes_packet_funcs(pkt_id, data)


class _PacketHandler(object):
    def __init__(self, frame):
        self.frame = frame

    def handle_dict_packets(self, pkt_id, data):
        return event_cbs.execute_dict_packet_funcs(pkt_id, data)

    def handle_bytes_packets(self, pkt_id, data):
        return event_cbs.execute_bytes_packet_funcs(pkt_id, data)


class _ConsoleCmdManager(object):
    """控制台命令注册表。"""

    def __init__(self):
        self.triggers = []

    def add_console_cmd_trigger(self, triggers, arg_prompt, usage=None,
                                on_trigger=None, **kwargs):
        """注册控制台命令。

        参数顺序对齐真实 ToolDelta：
        ``(triggers, arg_prompt, usage, on_trigger)``。
        """
        if isinstance(triggers, str):
            triggers = [triggers]
        self.triggers.append({
            "triggers": list(triggers),
            "arg_prompt": arg_prompt,
            "on_trigger": on_trigger,
            "usage": usage,
        })

    def get_console_cmd_triggers(self):
        return list(self.triggers)

    def process_console_input(self, text):
        for item in self.triggers:
            for trigger in item["triggers"]:
                if text == trigger or text.startswith(trigger + " "):
                    arg = text[len(trigger):].strip()
                    handler = item["on_trigger"]
                    if not callable(handler):
                        # 兼容旧版参数顺序写反的注册项
                        handler = item.get("usage")
                    if not callable(handler):
                        return None
                    try:
                        return handler(arg)
                    except Exception:
                        from .utils import _log_error
                        _log_error("console_cmd", sys.exc_info()[1])
        return None


class _Launcher(object):
    """启动器门面：只实现市场插件实际读取到的属性/方法。"""

    def __init__(self):
        self.events = []
        self.status = "running"
        self.serverNumber = None
        # 真正的 NeOmega 启动器对象；Vector 没有对应实现，插件若直接调用
        # ``launcher.omega`` 的高级能力会明确得到 None。
        self.omega = None

    def get_bot_name(self):
        return game_ctrl.bot_name

    def update_status(self, status):
        self.status = status

    def sendcmd(self, cmd, waitForResp=False, timeout=30):
        return game_ctrl.sendcmd(cmd, waitForResp, timeout)

    def sendwocmd(self, cmd):
        return game_ctrl.sendwocmd(cmd)

    def sendwscmd(self, cmd, waitForResp=False, timeout=30):
        return game_ctrl.sendwscmd(cmd, waitForResp, timeout)

    def sendaicmd(self, cmd, waitForResp=False, timeout=30):
        return game_ctrl.sendaicmd(cmd, waitForResp, timeout)


def _default_plugin_err(plugin_name, err):
    """默认插件出错回调：打印插件名与 traceback。"""
    import traceback
    try:
        fmts.print_err(
            "插件 <%s> 出现问题: %s\n%s"
            % (plugin_name, err, traceback.format_exc()))
    except Exception:
        pass


class ToolDelta(object):
    """框架门面对象（旧代码里也叫 ``Frame``）。"""

    def __init__(self):
        self.game_ctrl = game_ctrl
        self.players_maintainer = get_player_list(game_ctrl)
        self.plugin_group = _PluginGroup(self)
        self.packet_handler = _PacketHandler(self)
        self.cmd_manager = _ConsoleCmdManager()
        self.launcher = _Launcher()
        self.game_ctrl.launcher = self.launcher
        self.frame_exit_event = None
        # 插件出错回调：插件会读取并临时替换 ``frame.on_plugin_err``
        self.on_plugin_err = _default_plugin_err

    # ---- 基础访问 ----
    def get_game_control(self):
        return self.game_ctrl

    def get_players(self):
        return self.players_maintainer

    def get_plugin_api(self, api_name, version=None):
        return self.plugin_group.get_plugin_api(api_name, version)

    # ---- 控制台 ----
    def add_console_cmd_trigger(self, triggers, arg_prompt, usage=None,
                                on_trigger=None, **kwargs):
        self.cmd_manager.add_console_cmd_trigger(
            triggers, arg_prompt, usage, on_trigger, **kwargs)

    def get_console_cmd_triggers(self):
        """已注册的控制台命令列表（插件遍历转发用）。"""
        return self.cmd_manager.get_console_cmd_triggers()

    def process_console_input(self, text):
        return self.cmd_manager.process_console_input(text)

    # ---- 生命周期 ----
    def system_exit(self, reason="plugin request"):
        self.exit(reason)

    def exit(self, reason="plugin request"):
        eng = engine_module()
        if eng is None:
            return False
        for name in ("quitGame", "quit", "exit"):
            fn = getattr(eng, name, None)
            if fn is None:
                continue
            try:
                fn()
                return True
            except Exception:
                continue
        fmts.print_err("宿主没有可用的退出接口，无法执行 system_exit")
        return False

    def reload(self):
        eng = engine_module()
        if eng is not None:
            fn = getattr(eng, "reload", None)
            if fn is not None:
                try:
                    fn()
                    return True
                except Exception:
                    pass
        fmts.print_war("宿主没有可用的重载接口，忽略 reload()")
        return False


Frame = ToolDelta

_default_frame = None


def get_frame():
    global _default_frame
    if _default_frame is None:
        _default_frame = ToolDelta()
    return _default_frame


def set_frame(frame):
    global _default_frame
    _default_frame = frame


def plugin_entry(plugin_cls, api_name=None, api_version=None):
    """ToolDelta 插件入口：实例化插件并登记。

    既支持 ``entry = plugin_entry(MyPlugin)``，也支持
    ``@plugin_entry`` 装饰器写法。
    """
    if not isinstance(plugin_cls, type) or not issubclass(plugin_cls, Plugin):
        raise TypeError("plugin_entry 需要 Plugin 子类，收到 %r" % (plugin_cls,))

    frame = get_frame()
    try:
        instance = plugin_cls(frame)
    except SystemExit as exc:
        # 插件在构造阶段主动 ``sys.exit`` / ``raise SystemExit`` 时，宿主若
        # 直接 PyErr_Print 会终止整个进程。这里转换为 ``PluginSkip``，
        # 让加载器只跳过该插件。
        from .plugin_load.exceptions import PluginSkip
        raise PluginSkip(
            "插件 %s 在初始化时主动退出: %s"
            % (getattr(plugin_cls, "name", "") or plugin_cls.__name__, exc))
    name = getattr(instance, "name", "") or getattr(plugin_cls, "name", "")
    if not name:
        name = plugin_cls.__name__
    instance.name = name
    _plugins[name] = instance
    module_name = getattr(plugin_cls, "__module__", "")
    if module_name:
        _module_plugins[module_name] = instance

    apis = api_name or []
    if isinstance(apis, str):
        apis = [apis]
    version = api_version if api_version is not None else getattr(
        plugin_cls, "version", (0, 0, 1))
    for api in apis:
        _api_plugins[api] = (version, instance)
    return instance


__all__ = [
    "Frame",
    "GameCtrl",
    "Plugin",
    "ToolDelta",
    "all_plugins",
    "current_plugin_name",
    "get_frame",
    "get_plugin",
    "plugin_entry",
    "reset_plugins",
    "set_current_plugin_name",
    "set_frame",
]
