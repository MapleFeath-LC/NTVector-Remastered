# -*- coding: utf-8 -*-
"""游戏数据查询（对齐 ToolDelta ``tooldelta.game_utils``）。

两层 API：``GameUtils`` + 模块级单例 ``utils``（供 ``Plugin.utils``），
以及模块级同名函数（迁移用：``from tooldelta_framework.game_utils import getScore``）。

实现全部取自宿主 C 扩展 ``tooldelta``；本文件只抓实现并转发，不做计算。
"""

from ._runtime import native_module


class GameUtils(object):
    def __init__(self):
        self.__wait_msg = None
        self.__get_pos = None
        self.__get_pos_xyz = None
        self.__get_score = None
        self.__get_multi_score = None
        self.__get_target = None
        self.__is_cmd_success = None
        self.__get_item = None
        self.__get_block_tile = None
        self.__get_ticking_area_list = None
        self.__query_player_inventory = None
        self.__is_op = None

    def setup(self, native_mod=None):
        """从宿主 ``tooldelta`` C 扩展抓取实现；为空时保持未接线（离线模式）。

        每次调用都**先清空**再接线，状态确定（见 GameCtrl.setup 的同款说明）。
        """
        self.__wait_msg = None
        self.__get_pos = None
        self.__get_pos_xyz = None
        self.__get_score = None
        self.__get_multi_score = None
        self.__get_target = None
        self.__is_cmd_success = None
        self.__get_item = None
        self.__get_block_tile = None
        self.__get_ticking_area_list = None
        self.__query_player_inventory = None
        self.__is_op = None

        if native_mod is None:
            native_mod = native_module()
        if native_mod is None:
            return
        self.__wait_msg = getattr(native_mod, "waitMsg", None)
        self.__get_pos = getattr(native_mod, "getPos", None)
        self.__get_pos_xyz = getattr(native_mod, "getPosXYZ", None)
        self.__get_score = getattr(native_mod, "getScore", None)
        self.__get_multi_score = getattr(native_mod, "getMultiScore", None)
        self.__get_target = getattr(native_mod, "getTarget", None)
        self.__is_cmd_success = getattr(native_mod, "isCmdSuccess", None)
        self.__get_item = getattr(native_mod, "getItem", None)
        self.__get_block_tile = getattr(native_mod, "getBlockTile", None)
        self.__get_ticking_area_list = getattr(native_mod, "getTickingAreaList", None)
        self.__query_player_inventory = getattr(native_mod, "queryPlayerInventory", None)
        self.__is_op = getattr(native_mod, "is_op", None)

    def waitMsg(self, playername, timeout=30):
        """等待指定玩家在聊天栏发消息，超时返回 None。"""
        if self.__wait_msg:
            return self.__wait_msg(playername, timeout)
        return None

    def getPos(self, target, timeout=5):
        """玩家详细位置 dict {dimension, position:{x,y,z}, yRot}。"""
        if self.__get_pos:
            return self.__get_pos(target, timeout)
        return None

    def getPosXYZ(self, playername, timeout=30):
        """玩家坐标三元组 (x, y, z)。"""
        if self.__get_pos_xyz:
            return self.__get_pos_xyz(playername, timeout)
        return (0.0, 0.0, 0.0)

    def getScore(self, scb_name, target, timeout=30):
        """记分板分数（参数顺序：先记分板名，后目标）。"""
        if self.__get_score:
            return self.__get_score(scb_name, target, timeout)
        return 0

    def getMultiScore(self, scb_name, target, timeout=30):
        """某目标在指定记分板下的全部分数。"""
        if self.__get_multi_score:
            return self.__get_multi_score(scb_name, target, timeout)
        return {}

    def getTarget(self, selector, timeout=5):
        """目标选择器命中的实体名列表（selector 必须以 @ 开头）。"""
        if self.__get_target:
            return self.__get_target(selector, timeout)
        return []

    def isCmdSuccess(self, cmd, timeout=30):
        """命令是否执行成功。"""
        if self.__is_cmd_success:
            return self.__is_cmd_success(cmd, timeout)
        return False

    def getItem(self, target, itemName, itemSpecialID=-1, timeout=5):
        """玩家背包内指定物品的数量。"""
        if self.__get_item:
            return self.__get_item(target, itemName, itemSpecialID, timeout)
        return None

    def getBlockTile(self, x, y, z):
        """方块名（如 minecraft:stone）。"""
        if self.__get_block_tile:
            return self.__get_block_tile(x, y, z)
        return None

    def getTickingAreaList(self, timeout=5):
        """常加载区域列表。"""
        if self.__get_ticking_area_list:
            return self.__get_ticking_area_list(timeout)
        return {}

    def queryPlayerInventory(self, selector, timeout=5):
        """查询玩家背包原始数据（dict）。"""
        if self.__query_player_inventory:
            return self.__query_player_inventory(selector, timeout)
        return None

    def is_op(self, playername):
        """玩家是否为 OP。"""
        if self.__is_op:
            return self.__is_op(playername)
        return False


# 全局单例：插件通过 plugin.utils 访问的就是它
utils = GameUtils()


# ---------------------------------------------------------------------------
# 模块级函数（与 ToolDelta 调用形态一致）
# ---------------------------------------------------------------------------

def waitMsg(playername, timeout=30):
    return utils.waitMsg(playername, timeout)


def getPos(target, timeout=5):
    return utils.getPos(target, timeout)


def getPosXYZ(playername, timeout=30):
    return utils.getPosXYZ(playername, timeout)


def getScore(scb_name, target, timeout=30):
    return utils.getScore(scb_name, target, timeout)


def getMultiScore(scb_name, target, timeout=30):
    return utils.getMultiScore(scb_name, target, timeout)


def getTarget(selector, timeout=5):
    return utils.getTarget(selector, timeout)


def isCmdSuccess(cmd, timeout=30):
    return utils.isCmdSuccess(cmd, timeout)


def getItem(target, itemName, itemSpecialID=-1, timeout=5):
    return utils.getItem(target, itemName, itemSpecialID, timeout)


def getBlockTile(x, y, z):
    return utils.getBlockTile(x, y, z)


def getTickingAreaList(timeout=5):
    return utils.getTickingAreaList(timeout)


def queryPlayerInventory(selector, timeout=5):
    return utils.queryPlayerInventory(selector, timeout)


def is_op(playername):
    return utils.is_op(playername)


def get_all_player():
    """在线玩家名列表（ToolDelta ``game_utils.get_all_player``）。"""
    from .game_ctrl import game_ctrl
    return game_ctrl.allplayers()


def get_robotname():
    """机器人名字（ToolDelta ``game_utils.get_robotname``）。"""
    from .game_ctrl import game_ctrl
    return game_ctrl.bot_name
