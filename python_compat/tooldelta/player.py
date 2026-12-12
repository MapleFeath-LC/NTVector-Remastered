# -*- coding: utf-8 -*-
"""玩家对象与在线玩家表（对齐 ToolDelta ``internal.types.Player``）。"""

import json
import threading
import time

from ._runtime import get_module, native_module


class Abilities(object):
    """玩家能力（只保留插件常用的权限字段）。"""

    def __init__(self, command_permissions=0, **kwargs):
        self.command_permissions = command_permissions
        for key, value in kwargs.items():
            setattr(self, key, value)

    def __repr__(self):
        return "Abilities(command_permissions=%r)" % (self.command_permissions,)


# 插件 setAbilities() 的结果：宿主没有下发 PlayerAbilities 的出站通道（实际能力由
# 服务端 UpdateAbilities(187) 决定），这里先按玩家名缓存，让同一个进程内的读写一致。
_ability_cache = {}


class QueriedInventoryItemEnchant(object):
    def __init__(self, level=0, name="", type=0):
        self.level = level
        self.name = name
        self.type = type

    @classmethod
    def from_dict(cls, dic):
        return cls(level=dic.get("level", 0), name=dic.get("name", ""),
                   type=dic.get("type", 0))


class QueriedInventoryItem(object):
    def __init__(self, aux=0, enchantments=None, freeStackSize=0, id="",
                 maxStackSize=0, namespace="", stackSize=0):
        self.aux = aux
        self.enchantments = enchantments or []
        self.freeStackSize = freeStackSize
        self.id = id
        self.maxStackSize = maxStackSize
        self.namespace = namespace
        self.stackSize = stackSize

    @classmethod
    def from_dict(cls, dic):
        return cls(
            aux=dic.get("aux", 0),
            enchantments=[QueriedInventoryItemEnchant.from_dict(e)
                          for e in dic.get("enchantments", [])],
            freeStackSize=dic.get("freeStackSize", 0),
            id=dic.get("id", ""),
            maxStackSize=dic.get("maxStackSize", 0),
            namespace=dic.get("namespace", ""),
            stackSize=dic.get("stackSize", 0),
        )


class QueriedInventory(object):
    def __init__(self, first=0, last=0, slotCount=0, slots=None):
        self.first = first
        self.last = last
        self.slotCount = slotCount
        self.slots = slots or []

    @classmethod
    def from_dict(cls, dic):
        return cls(
            first=dic.get("first", 0),
            last=dic.get("last", 0),
            slotCount=dic.get("slotCount", 0),
            slots=[QueriedInventoryItem.from_dict(slot) if slot else None
                   for slot in dic.get("slots", [])],
        )


class Player(object):
    def __init__(self, name="", uuid="", xuid="", unique_id=0,
                 runtime_id=0, is_op=False, build_platform=0,
                 device_id="", **kwargs):
        self.name = name
        self.uuid = uuid
        self.xuid = xuid
        self.unique_id = unique_id
        self.runtime_id = runtime_id
        self._is_op = bool(is_op)
        self.build_platform = build_platform
        self.device_id = device_id
        for key, value in kwargs.items():
            setattr(self, key, value)

    # ---- 基础信息 ----
    def __str__(self):
        return self.name

    def __repr__(self):
        return "Player(%r)" % self.name

    def __eq__(self, other):
        if isinstance(other, Player):
            return self.name == other.name
        if isinstance(other, str):
            return self.name == other
        return False

    def __hash__(self):
        return hash(self.name)

    def is_op(self):
        if self._is_op:
            return True
        from .game_utils import utils as game_utils
        try:
            return bool(game_utils.is_op(self.name))
        except Exception:
            return False

    @property
    def abilities(self):
        cached = _ability_cache.get(self.name)
        if cached is not None:
            return cached
        return Abilities(3 if self.is_op() else 0)

    @abilities.setter
    def abilities(self, abilities):
        self.setAbilities(abilities)

    def setAbilities(self, abilities, upload=True):
        """设置玩家能力。

        参考实现会再发一条 PlayerAbilities 给服务端；本宿主只接收
        UpdateAbilities(187)，没有出站通道，因此这里只更新本地缓存
        （同一进程内 ``player.abilities`` 立即读到新值），upload 参数保留
        以兼容调用形态。
        """
        _ability_cache[self.name] = abilities
        return abilities

    @property
    def safe_name(self):
        return '"%s"' % self.name

    def getSelector(self):
        from .utils import to_player_selector
        return to_player_selector(self.name)

    # ---- 位置 / 背包 / 计分板 ----
    def getPos(self, timeout=5):
        """(dimension, x, y, z) —— 与参考实现 Player.getPos 同形。

        旧实现只回 (x, y, z)，插件按参考实现写 ``dim, x, y, z = player.getPos()``
        会直接 ValueError。
        """
        from .game_utils import utils as game_utils
        data = game_utils.getPos(self.name, timeout)
        if not data:
            return None
        pos = data.get("position") or {}
        return (data.get("dimension", 0),
                pos.get("x", 0.0), pos.get("y", 0.0), pos.get("z", 0.0))

    def getItemCount(self, item_name):
        from .game_utils import utils as game_utils
        item = game_utils.getItem(self.name, item_name)
        if isinstance(item, dict):
            return item.get("Count", item.get("count", 0))
        return item or 0

    def getScore(self, scoreboard_name):
        from .game_utils import utils as game_utils
        return game_utils.getScore(scoreboard_name, self.name)

    def queryInventory(self):
        from .game_utils import utils as game_utils
        raw = game_utils.queryPlayerInventory(self.name)
        if raw is None:
            return None
        if isinstance(raw, (bytes, bytearray)):
            try:
                raw = raw.decode("utf-8", "ignore")
            except Exception:
                return None
        if isinstance(raw, str):
            try:
                raw = json.loads(raw)
            except Exception:
                return None
        if isinstance(raw, dict):
            try:
                return QueriedInventory.from_dict(raw)
            except Exception:
                return raw
        return raw

    # ---- 展示 ----
    def show(self, msg):
        from .game_ctrl import game_ctrl
        return game_ctrl.say_to(self.name, msg)

    def setTitle(self, msg):
        from .game_ctrl import game_ctrl
        return game_ctrl.sendwocmd(
            '/title %s title %s' % (self.getSelector(), msg))

    def setActionbar(self, msg):
        from .game_ctrl import game_ctrl
        return game_ctrl.sendwocmd(
            '/title %s actionbar %s' % (self.getSelector(), msg))

    def input(self, prompt="", timeout=30):
        from .game_utils import utils as game_utils
        if prompt:
            self.show(prompt)
        return game_utils.waitMsg(self.name, timeout)


class PlayerList(object):
    """在线玩家表，数据来自 neolib.get_all_online_players()。"""

    # 查询缓存窗口（秒）。聊天热路径上一次消息可能连查多名玩家
    #（getPlayerByXUID / get / __len__），原先每个查询都全量 json.loads + 重建
    # Player 对象，开销按在线人数线性放大。refresh() 仍是「强制重建」，
    # 事件驱动的刷新（bootstrap 的 on_player_list）不受这里影响。
    _QUERY_CACHE_SECONDS = 0.5

    def __init__(self, game_ctrl=None):
        self._game_ctrl = game_ctrl
        self._players = {}
        self._lock = threading.RLock()
        self._last_refresh = 0.0

    # ---- 刷新 ----
    def refresh(self):
        data = self._refresh_from_neolib()
        if data is None:
            data = self._refresh_from_native()
        if data is None:
            return list(self._players.values())
        new_players = {}
        for item in data:
            if isinstance(item, str):
                name = item
                others = {}
            elif isinstance(item, dict):
                name = item.get("name", "")
                others = item
            else:
                continue
            if not name:
                continue
            player = Player(
                name=name,
                uuid=others.get("uuid", ""),
                xuid=others.get("xuid", ""),
                unique_id=others.get("entity_unique_id",
                                     others.get("unique_id", 0)),
                runtime_id=others.get("runtime_id", 0),
                is_op=others.get("is_op", False),
                build_platform=others.get("build_platform", 0),
                device_id=others.get("device_id", "") or "",
            )
            new_players[name] = player
        with self._lock:
            self._players = new_players
            self._last_refresh = time.monotonic()
            return list(self._players.values())

    def _ensure(self):
        """查询用的轻量入口：距上次刷新不足窗口时直接复用现有表。"""
        with self._lock:
            if self._last_refresh > 0.0 and (
                time.monotonic() - self._last_refresh < self._QUERY_CACHE_SECONDS
            ):
                return
        self.refresh()

    @staticmethod
    def _refresh_from_neolib():
        """neolib 的玩家数据；模块不可用 / 调用失败时返回 None（表示无数据源）。

        宿主 ``py_neolib`` 的导出函数返回 ``bytes``（PyBytes），必须先解码，
        否则 JSON 永远解析成空表（表现为 ``game_ctrl.players`` 为空）。
        """
        mod = get_module("neolib")
        if mod is None:
            return None
        try:
            raw = mod.get_all_online_players()
        except Exception:
            return None
        if isinstance(raw, (bytes, bytearray)):
            try:
                raw = raw.decode("utf-8", "ignore")
            except Exception:
                return None
        if isinstance(raw, str):
            if not raw.strip():
                return None
            try:
                data = json.loads(raw)
            except Exception:
                return None
            if isinstance(data, list):
                return data
            if isinstance(data, dict):
                players = data.get("players")
                if isinstance(players, list):
                    return players
            return None
        if isinstance(raw, (list, tuple)):
            return list(raw)
        return None

    @staticmethod
    def _refresh_from_native():
        """宿主原生 ``tooldelta.allplayers()``（list[str]）；不可用时返回 None。"""
        mod = native_module()
        if mod is None:
            return None
        fn = getattr(mod, "allplayers", None)
        if fn is None:
            return None
        try:
            names = fn()
        except Exception:
            return None
        if not isinstance(names, (list, tuple)):
            return None
        return [str(name) for name in names if name]

    # ---- 查询 ----
    def getAllPlayers(self):
        return list(self.refresh())

    def get(self, name, default=None):
        self._ensure()
        with self._lock:
            return self._players.get(name, default)

    def getPlayer(self, name):
        return self.get(name)

    def getPlayerByName(self, name):
        return self.get(name)

    def getPlayerByXUID(self, xuid):
        self._ensure()
        with self._lock:
            for player in self._players.values():
                if player.xuid == xuid:
                    return player
        return None

    def getPlayerByUniqueID(self, unique_id):
        self._ensure()
        with self._lock:
            for player in self._players.values():
                if player.unique_id == unique_id:
                    return player
        return None

    def getBotInfo(self):
        from .game_ctrl import game_ctrl
        name = game_ctrl.bot_name or ""
        player = self.get(name)
        if player is None:
            player = Player(name)
        return player

    def __iter__(self):
        self._ensure()
        with self._lock:
            return iter(list(self._players.values()))

    def __len__(self):
        self._ensure()
        with self._lock:
            return len(self._players)

    def __contains__(self, name):
        return self.get(name) is not None

    def __getitem__(self, name):
        player = self.get(name)
        if player is None:
            raise KeyError(name)
        return player


_player_list = None
_player_list_lock = threading.Lock()


def get_player_list(game_ctrl=None):
    global _player_list
    with _player_list_lock:
        if _player_list is None:
            _player_list = PlayerList(game_ctrl)
    return _player_list
