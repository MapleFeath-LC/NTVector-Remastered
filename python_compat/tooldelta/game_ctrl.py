# -*- coding: utf-8 -*-
"""游戏控制器（对齐 ToolDelta ``frame.GameCtrl``）。

把宿主 C 扩展 ``tooldelta`` 的实现注入成对象属性，让插件只用
``game_ctrl.sendcmd(...)`` 这类调用，不关心底层由哪个原生模块提供。

注入时机：包 ``__init__`` 在导入时调用一次 :meth:`GameCtrl.setup`。
"""

from ._runtime import native_module


class GameCtrl(object):
    def __init__(self):
        self.__bot_name_fn = None     # 宿主 tooldelta.get_robotname（进服后才取得到值）
        self.__native = None          # 模块句柄缓存，避免每次调用都查 sys.modules
        self.__sendcmd = None
        self.__sendwscmd = None
        self.__sendwocmd = None
        self.__say_to = None
        self.__allplayers = None
        self.__sendaicmdonly = None
        self.__sendaicmd_with_resp = None
        self.__get_player_pos = None
        self.__sendpacket = None
        self.__notify_to_server = None
        self.__cbrelay_run = None
        self.__cbrelay_set = None
        self.__cbrelay_build = None
        self.__cbrelay_stats = None
        self.launcher = None

    @property
    def bot_name(self):
        """机器人名字。

        setup() 发生在 bootstrap 阶段（此时尚未进服，宿主 get_robotname() 返回 None），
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
        self.__sendwscmd = None
        self.__sendwocmd = None
        self.__say_to = None
        self.__allplayers = None
        self.__sendaicmdonly = None
        self.__sendaicmd_with_resp = None
        self.__get_player_pos = None
        self.__sendpacket = None
        self.__notify_to_server = None
        self.__cbrelay_run = None
        self.__cbrelay_set = None
        self.__cbrelay_build = None
        self.__cbrelay_stats = None
        self.__bot_name_fn = None

        if native_mod is None:
            native_mod = native_module()
        if native_mod is None:
            return

        self.__native = native_mod
        self.__sendcmd = getattr(native_mod, "sendcmd", None)
        self.__sendwscmd = getattr(native_mod, "sendwscmd", None)
        self.__sendwocmd = getattr(native_mod, "sendwocmd", None)
        self.__say_to = getattr(native_mod, "rawText", None)
        self.__allplayers = getattr(native_mod, "allplayers", None)
        self.__sendaicmdonly = getattr(native_mod, "sendaicmdonly", None)
        self.__sendaicmd_with_resp = getattr(
            native_mod, "sendaicmd_with_resp", None)
        self.__get_player_pos = self._resolve_player_pos_fn(native_mod)
        self.__sendpacket = getattr(native_mod, "sendpacket", None)
        self.__notify_to_server = getattr(native_mod, "notify_to_server", None)
        # 命令方块中继（原生 cbrelay）：长命令/ai 通道不可用时的第二条执行通路
        self.__cbrelay_run = getattr(native_mod, "cbrelay_run", None)
        self.__cbrelay_set = getattr(native_mod, "cbrelay_set", None)
        self.__cbrelay_build = getattr(native_mod, "cbrelay_build", None)
        self.__cbrelay_stats = getattr(native_mod, "cbrelay_stats", None)
        # 只记函数；名字要等进服后才有效（见 bot_name property）
        self.__bot_name_fn = getattr(native_mod, "get_robotname", None)

    @staticmethod
    def _resolve_player_pos_fn(native_mod):
        """坐标查询函数：优先 engine.get_player_pos（命令式 /querytarget，
        可查任意玩家），其次 tooldelta.getPosXYZ（本地状态缓存）。"""
        fn = getattr(native_mod, "get_player_pos", None)
        if fn is not None:
            return fn
        try:
            from ._runtime import engine_module
            eng = engine_module()
            if eng is not None:
                fn = getattr(eng, "get_player_pos", None)
                if fn is not None:
                    return fn
        except Exception:
            pass
        return getattr(native_mod, "getPosXYZ", None)

    # ---------------- 发送类 ----------------

    def sendcmd(self, cmd, waitForResp=False, timeout=30):
        """发送命令；``waitForResp=True`` 时返回 :class:`Packet_CommandOutput`。"""
        if not self.__sendcmd:
            return None
        result = self.__sendcmd(cmd, waitForResp, timeout)
        if waitForResp:
            from .internal.types import Packet_CommandOutput
            return Packet_CommandOutput.load(result)
        return result

    def sendwocmd(self, cmd):
        """发送 ``SuppressOutput=True`` 的命令（不回显、不等待响应）。"""
        if self.__sendwocmd:
            return self.__sendwocmd(cmd)
        return None

    def sendwscmd(self, cmd, waitForResp=False, timeout=30):
        """发送 WebSocket 身份的命令（origin=AutomationPlayer）。

        签名对齐 ToolDelta: ``sendwscmd(cmd, waitForResp=False, timeout=30)``。
        与 ``sendcmd``（origin=Player）是两个独立实现，不能互相委托：
        租赁服通常按 WebSocket 身份授权指令，混用会让命令被静默拒绝。
        ``waitForResp=True`` 时同样包装成 Packet_CommandOutput。
        """
        fn = self.__sendwscmd or self.__sendcmd
        if not fn:
            return None
        result = fn(cmd, waitForResp, timeout)
        if waitForResp:
            from .internal.types import Packet_CommandOutput
            return Packet_CommandOutput.load(result)
        return result

    def sendwscmd_with_resp(self, cmd, timeout=30):
        """ToolDelta 旧名：发送命令并等待响应。"""
        return self.sendwscmd(cmd, True, timeout)

    def sendwocmd_with_resp(self, cmd, timeout=30):
        return self.sendcmd(cmd, True, timeout)

    def sendcmd_with_resp(self, cmd, timeout=30):
        return self.sendcmd(cmd, True, timeout)

    def player_title(self, target, title):
        return self.sendwocmd('/title %s title %s' % (
            _selector(target), title))

    def player_subtitle(self, target, subtitle):
        return self.sendwocmd('/title %s subtitle %s' % (
            _selector(target), subtitle))

    def player_actionbar(self, target, text):
        return self.sendwocmd('/title %s actionbar %s' % (
            _selector(target), text))

    def say(self, msg):
        """以 ``/say`` 广播一条消息。"""
        if self.__sendcmd:
            return self.__sendcmd("/say " + str(msg), False, 30)
        return False

    def say_to(self, player, msg):
        """只给指定玩家发一条消息（tellraw 通道）。"""
        name = getattr(player, "name", player)
        if self.__say_to:
            return self.__say_to(name, str(msg))
        return False

    def sendaicmdonly(self, command):
        """只走 AI 命令通道（ToolDelta ``sendaicmdonly``）。"""
        if self.__sendaicmdonly:
            return self.__sendaicmdonly(command)
        return None

    def sendaicmd(self, cmd, waitForResp=False, timeout=30):
        """发送 AI 命令；``waitForResp=True`` 时等待并返回响应。"""
        if waitForResp:
            return self.sendaicmd_with_resp(cmd, timeout)
        if self.__sendaicmdonly:
            return self.__sendaicmdonly(cmd)
        return None

    def sendaicmd_with_resp(self, cmd, timeout=30):
        """发送 AI 命令并等待响应（ToolDelta ``sendaicmd_with_resp``）。"""
        if self.__sendaicmd_with_resp:
            try:
                # C 扩展口径是毫秒；插件口径是秒
                return self.__sendaicmd_with_resp(cmd, int(timeout * 1000))
            except TypeError:
                return self.__sendaicmd_with_resp(cmd)
            except Exception:
                return None
        return None

    # ---------------- 命令方块中继（原生 cbrelay） ----------------

    def relay_setup(self, x, y, z, count=8):
        """配置一排命令方块的起点与数量（沿 +X 排列，count 1~64）。"""
        if not self.__cbrelay_set:
            return None
        return self.__cbrelay_set(x, y, z, count)

    def relay_build(self, facing=1):
        """铺设方块列并加常加载区（``setblock command_block`` + ``tickingarea``）。"""
        if not self.__cbrelay_build:
            return None
        return self.__cbrelay_build(facing)

    def relay_stats(self):
        """中继状态：``{configured, enabled, count, built, busy, ai, block, failed}``。"""
        if not self.__cbrelay_stats:
            return None
        return self.__cbrelay_stats()

    def relay_run(self, cmd, timeout_ms=5000, mode=0):
        """执行一条命令：``mode 0`` 先走 AI 通道，超长/不可用才落命令方块。

        返回 ``{ok, via, elapsed_ms, messages, error}``；``via`` 是 ``"ai"`` 或 ``"block"``。
        """
        if not self.__cbrelay_run:
            return None
        return self.__cbrelay_run(cmd, timeout_ms, mode)

    def sendcmd_relay(self, cmd, timeout_ms=5000):
        """长命令优先走中继（aiCommand → 命令方块），失败回退普通通道。"""
        result = self.relay_run(cmd, timeout_ms, 0)
        if isinstance(result, dict) and result.get("ok"):
            return True
        return self.sendwocmd(cmd)

    def sendPacket(self, pktID, pkt):
        """向服务端投递一个原始包（委托 tooldelta C 扩展）。"""
        if self.__sendpacket:
            return self.__sendpacket(pktID, pkt)
        return None

    def notifyToServer(self, gameNs, modNs, eventName, eventData=None):
        """向服务端发送 ModEvent（委托 tooldelta C 扩展）。

        ``eventData`` 可以是 dict/list/str/int/float/bool/None 等任意可编码对象，
        对齐 ToolDelta ``game_utils.notifyToServer``（事件数据是对象，不是 JSON 串）。
        """
        if self.__notify_to_server:
            return self.__notify_to_server(gameNs, modNs, eventName, eventData)
        return None

    # ---------------- 查询类 ----------------

    @property
    def players(self):
        """在线玩家表（ToolDelta ``game_ctrl.players``）。"""
        from .player import get_player_list
        return get_player_list(self)

    @property
    def allplayers(self):
        """在线玩家名列表（市场插件常用 ``len(game_ctrl.allplayers)``）。"""
        try:
            return [player.name for player in self.players]
        except Exception:
            return []

    def get_player_pos(self, player_name):
        """玩家坐标三元组。"""
        if self.__get_player_pos:
            pos = self.__get_player_pos(player_name)
            # engine.get_player_pos 返回 {"x","y","z","y_rot","dimension"}，
            # ToolDelta 语义只取三元组。
            if isinstance(pos, dict):
                return (pos.get("x", 0), pos.get("y", 0), pos.get("z", 0))
            return pos
        return (0, 0, 0)

    def getTarget(self, target):
        from .game_utils import utils as game_utils
        return game_utils.getTarget(target)

    def getScore(self, scb_name, target):
        from .game_utils import utils as game_utils
        return game_utils.getScore(scb_name, target)

    def getItem(self, target, item_name):
        from .game_utils import utils as game_utils
        return game_utils.getItem(target, item_name)

    def is_op(self, target):
        from .game_utils import utils as game_utils
        return game_utils.is_op(target)


def _selector(target):
    from .utils import to_player_selector
    return to_player_selector(getattr(target, "name", target))


game_ctrl = GameCtrl()
