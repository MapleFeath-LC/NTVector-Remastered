# -*- coding: utf-8 -*-
"""游戏控制器（对齐 ToolDelta ``frame.GameCtrl``）。

把宿主 C 扩展 ``tooldelta`` 的实现注入成对象属性，让插件只用
``game_ctrl.sendcmd(...)`` 这类调用，不关心底层由哪个原生模块提供。

注入时机：包 ``__init__`` 在导入时调用一次 :meth:`GameCtrl.setup`。
"""

from ._runtime import native_module


class GameCtrl(object):
    def __init__(self):
        self.__bot_name_fn = None     # 宿主 tooldelta.bot_name（进服后才取得到值）
        self.__native = None          # 模块句柄缓存，避免每次调用都查 sys.modules
        self.__sendcmd = None
        self.__sendwocmd = None
        self.__say_to = None
        self.__allplayers = None
        self.__sendaicmdonly = None
        self.__get_player_pos = None
        self.__sendpacket = None
        self.__notify_to_server = None

    @property
    def bot_name(self):
        """机器人名字。

        setup() 发生在 bootstrap 阶段（此时尚未进服，宿主 bot_name() 返回 None），
        因此不能在 setup 时缓存结果，而要等插件真正用到时再向宿主取；
        每次读取都取最新值，服务端在 PlayerList 里改名后也能立刻反映。
        """
        if self.__bot_name_fn is None:
            return ""
        try:
            return self.__bot_name_fn() or ""
        except Exception:
            return ""

    def setup(self, native_mod=None):
        """从宿主 ``tooldelta`` C 扩展抓取实现；为空时保持未接线（离线模式）。

        每次调用都**先清空**再接线：这样「实现来源变了」或「宿主模块缺失」时
        状态是确定的，不会残留上一次的旧函数指针。
        """
        self.__native = None
        self.__sendcmd = None
        self.__sendwocmd = None
        self.__say_to = None
        self.__allplayers = None
        self.__sendaicmdonly = None
        self.__get_player_pos = None
        self.__sendpacket = None
        self.__notify_to_server = None
        self.__bot_name_fn = None

        if native_mod is None:
            native_mod = native_module()
        if native_mod is None:
            return

        self.__native = native_mod
        self.__sendcmd = getattr(native_mod, "sendcmd", None)
        self.__sendwocmd = getattr(native_mod, "sendwocmd", None)
        self.__say_to = getattr(native_mod, "say_to", None)
        self.__allplayers = getattr(native_mod, "allplayers", None)
        self.__sendaicmdonly = getattr(native_mod, "sendaicmdonly", None)
        self.__get_player_pos = getattr(native_mod, "get_player_pos", None)
        self.__sendpacket = getattr(native_mod, "sendpacket", None)
        self.__notify_to_server = getattr(native_mod, "notify_to_server", None)
        # 只记函数；名字要等进服后才有效（见 bot_name property）
        self.__bot_name_fn = getattr(native_mod, "bot_name", None)

    # ---------------- 发送类 ----------------

    def sendcmd(self, cmd, waitForResp=False, timeout=30):
        """发送命令；``waitForResp=True`` 时返回响应 dict，否则返回 None。"""
        if self.__sendcmd:
            return self.__sendcmd(cmd, waitForResp, timeout)
        return None

    def sendwocmd(self, cmd):
        """发送 ``SuppressOutput=True`` 的命令（不回显、不等待响应）。"""
        if self.__sendwocmd:
            return self.__sendwocmd(cmd)
        return None

    def sendwscmd(self, cmd, waitForResp=False, timeout=30):
        """发送需要响应的 WebSocket 命令。

        签名对齐 ToolDelta: ``sendwscmd(cmd, waitForResp=False, timeout=30)``。

        注：C 扩展里 ``sendwscmd`` 与 ``sendcmd`` 是**同一个实现**的两个名字
        （方法表级别名），所以这里直接复用已缓存的 sendcmd。
        """
        if self.__sendcmd:
            return self.__sendcmd(cmd, waitForResp, timeout)
        return None

    def say(self, msg):
        """以 ``/say`` 广播一条消息。"""
        if self.__sendcmd:
            return self.__sendcmd("/say " + str(msg), False, 30)
        return False

    def say_to(self, player, msg):
        """只给指定玩家发一条消息（tellraw 通道）。"""
        if self.__say_to:
            return self.__say_to(player, str(msg))
        return False

    def sendaicmdonly(self, command):
        """只走 AI 命令通道（ToolDelta ``sendaicmdonly``）。"""
        if self.__sendaicmdonly:
            return self.__sendaicmdonly(command)
        return None

    def sendPacket(self, pktID, pkt):
        """向服务端投递一个原始包（委托 tooldelta C 扩展）。"""
        if self.__sendpacket:
            return self.__sendpacket(pktID, pkt)
        return None

    def notifyToServer(self, gameNs, modNs, eventName, dataJson=None):
        """向服务端发送 ModEvent（委托 tooldelta C 扩展）。"""
        if self.__notify_to_server:
            return self.__notify_to_server(gameNs, modNs, eventName, dataJson)
        return None

    # ---------------- 查询类 ----------------

    def allplayers(self):
        """在线玩家名列表。"""
        if self.__allplayers:
            return self.__allplayers()
        return []

    def get_player_pos(self, player_name):
        """玩家坐标三元组。"""
        if self.__get_player_pos:
            return self.__get_player_pos(player_name)
        return (0, 0, 0)


game_ctrl = GameCtrl()
