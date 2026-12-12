# -*- coding: utf-8 -*-
"""插件基类与框架入口（对齐 ToolDelta ``tooldelta.frame``）。

``Plugin`` 是插件基类，``ToolDelta`` 是它的别名。
``Listen*`` 装饰器只往 :mod:`tooldelta_framework.event_cbs` 的注册表登记回调，
真正的派发由宿主事件驱动（``ListenPacket`` / ``ListenBytesPacket`` 按 ``packet_id`` 分桶）。
"""

from ._runtime import string_types, engine_module, native_module
from . import constants as constants_module
from . import event_cbs
from .config import cfg
from .fmts import fmts
from .game_ctrl import GameCtrl, game_ctrl
from .game_utils import GameUtils, utils
from .chat import Chat
from .player import Player


# ---------------------------------------------------------------------------
# plugin_entry：插件元信息占位（真实值由宿主/插件目录提供）
# ---------------------------------------------------------------------------

class _PluginEntry(object):
    def __init__(self):
        self.plugin_name = "vectorbuild_compat"
        self.version = "1.0.0"
        self.author = "Vectorbuild"


plugin_entry = _PluginEntry()


# ---------------------------------------------------------------------------
# 占位类型（原实现导出的名字，保持存在以免破坏导入）
# ---------------------------------------------------------------------------

class ListenActive(object):
    """监听「激活」的通知类型（占位）。"""
    pass


class _CompatFrame(object):
    """Frame 的兼容占位类型。"""
    pass


class _PluginGroupStub(object):
    """插件组占位类型。"""
    pass


# ---------------------------------------------------------------------------
# Plugin
# ---------------------------------------------------------------------------

class Plugin(object):
    def __init__(self, plugin_entry_inst=None, game_ctrl_inst=None,
                 game_utils_inst=None, chat_inst=None, player_inst=None):
        self.plugin_entry = plugin_entry_inst or plugin_entry
        self.game_ctrl = game_ctrl_inst or game_ctrl
        self.utils = game_utils_inst or utils
        self.chat = chat_inst or Chat()
        self.player = player_inst or Player("bot")
        self.fmts = fmts
        self.cfg = cfg
        # 两个原生模块句柄，职责分开（不要混用）：
        #   engine = 宿主原始能力；native = C 扩展 tooldelta（ToolDelta 对齐层 + Vector 原生）
        self.engine = engine_module()
        self.native = native_module()
        self.constants = constants_module

    @classmethod
    def new(cls, plugin_entry_inst, **kwargs):
        return cls(plugin_entry_inst,
                   kwargs.get("game_ctrl"),
                   kwargs.get("game_utils"),
                   kwargs.get("chat"),
                   kwargs.get("player"))

    def start(self):
        return self.activate()

    def activate(self):
        """插件激活钩子；基类默认返回 True，子类可覆写。"""
        return True

    # ---------------- 生命周期类监听 ----------------

    @classmethod
    def ListenActive(cls, func):
        event_cbs.on_active_cbs().append((0, func))
        return func

    @classmethod
    def ListenPreload(cls, func):
        event_cbs.on_preload_cbs().append((0, func))
        return func

    @classmethod
    def ListenFrameExit(cls, func):
        event_cbs.on_frame_exit_cbs().append((0, func))
        return func

    @classmethod
    def ListenSettings(cls, func):
        # 设置类监听当前无需注册（宿主无对应事件源），保持调用方写法可用
        return func

    # ---------------- 玩家/世界类监听 ----------------

    @classmethod
    def ListenPlayerJoin(cls, func):
        event_cbs.on_player_join_cbs().append((0, func))
        return func

    @classmethod
    def ListenPlayerPreJoin(cls, func):
        """玩家**即将**进入世界时触发（对齐 ToolDelta ``ListenPlayerPreJoin``）。

        回调形参与本框架其它 Listen* 一致，是 ``constants.ChatEvent``
        （``evt.player`` 为玩家名）；ToolDelta 原版直接给 ``Player`` 对象。
        派发入口是 ``event_cbs.execute_player_pre_join``。
        """
        event_cbs.on_player_pre_join_cbs().append((0, func))
        return func

    @classmethod
    def ListenPlayerLeave(cls, func):
        event_cbs.on_player_leave_cbs().append((0, func))
        return func

    @classmethod
    def ListenDeath(cls, func):
        event_cbs.on_death_cbs().append((0, func))
        return func

    @classmethod
    def ListenAttack(cls, func):
        event_cbs.on_attack_cbs().append((0, func))
        return func

    @classmethod
    def ListenSleep(cls, func):
        event_cbs.on_sleep_cbs().append((0, func))
        return func

    @classmethod
    def ListenWeather(cls, func):
        event_cbs.on_weather_cbs().append((0, func))
        return func

    # ---------------- 聊天类监听 ----------------

    @classmethod
    def ListenChat(cls, func):
        event_cbs.on_chat_cbs().append((0, func))
        return func

    @classmethod
    def ListenCommand(cls, command_name, func):
        """精确匹配 ``/cmd`` 或 ``/cmd 参数...``。

        原实现用子串匹配，``/kill`` 会误命中 ``/killall``。
        """
        cmd_prefix = "/" + command_name.lower()

        def _wrapper(event):
            msg = getattr(event, "msg_lower", None)
            if msg is None:
                m = getattr(event, "msg", "")
                msg = m.lower() if isinstance(m, string_types) else ""
            if msg == cmd_prefix or msg.startswith(cmd_prefix + " "):
                return func(event)
            return None

        event_cbs.on_chat_cbs().append((0, _wrapper))
        return func

    @classmethod
    def ListenMessage(cls, message_name, func):
        """子串匹配（语义即「消息包含某文本」），复用事件上预计算的 msg_lower。"""
        target = message_name.lower()

        def _wrapper(event):
            msg = getattr(event, "msg_lower", None)
            if msg is None:
                m = getattr(event, "msg", "")
                msg = m.lower() if isinstance(m, string_types) else ""
            if msg and target in msg:
                return func(event)
            return None

        event_cbs.on_chat_cbs().append((0, _wrapper))
        return func

    # ---------------- 数据包类监听 ----------------

    @classmethod
    def ListenPacket(cls, packet_id, func):
        """注册 dict 形态包回调（packet_id=None 表示监听所有包）。"""
        event_cbs.dict_packet_funcs(packet_id).append((0, func))
        return func

    @classmethod
    def ListenBytesPacket(cls, packet_id, func):
        """注册原始字节包回调（packet_id=None 表示监听所有包）。"""
        event_cbs.bytes_packet_funcs(packet_id).append((0, func))
        return func

    @classmethod
    def ListenInternalBroadcast(cls, event_name, func):
        """监听内部广播；仅当事件名匹配时才回调。"""
        def _wrapper(evt):
            if isinstance(event_name, string_types):
                if getattr(evt, "evt_name", None) == event_name:
                    return func(evt)
            return None

        event_cbs.broadcast_listener().append((0, _wrapper))
        return func

    # ---------------- 移动类监听（直接挂宿主 engine 事件） ----------------

    @classmethod
    def ListenMove(cls, func):
        eng = engine_module()
        if eng is not None:
            eng.register(func, "on_move_player")
        return func

    @classmethod
    def ListenLocalMove(cls, func):
        eng = engine_module()
        if eng is not None:
            eng.register(func, "on_local_move_player")
        return func

    # ---------------- 其它 ----------------

    @classmethod
    def GetPluginAPI(cls):
        """返回本框架对外暴露的 API 字典（供插件运行时自省）。"""
        return {
            "GameCtrl": GameCtrl,
            "GameUtils": GameUtils,
            "Chat": Chat,
            "Player": Player,
            "fmts": fmts,
            "cfg": cfg,
            "plugin_entry": plugin_entry,
            "event_cbs": event_cbs,
            "constants": constants_module,
        }

    def BroadcastEvent(self, event_name, data=None):
        return event_cbs.execute_broadcast_event(event_name, data)


# ToolDelta 里 Plugin 与其入口类同名，这里保持一致
ToolDelta = Plugin
Frame = _CompatFrame

FrameExit = constants_module.FrameExit
InternalBroadcast = constants_module.InternalBroadcast
