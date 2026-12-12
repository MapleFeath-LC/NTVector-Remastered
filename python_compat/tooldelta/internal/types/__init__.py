# -*- coding: utf-8 -*-
"""工具类型（对齐 ToolDelta ``tooldelta.internal.types``）。"""

from ...chat import Chat
from ...player import (
    Abilities,
    Player,
    QueriedInventory,
    QueriedInventoryItem,
    QueriedInventoryItemEnchant,
)


class UnreadyPlayer(Player):
    pass


class InternalBroadcast(object):
    def __init__(self, evt_name="", data=None):
        self.evt_name = evt_name
        self.data = data

    def __repr__(self):
        return "InternalBroadcast(%r, %r)" % (self.evt_name, self.data)


class FrameExit(object):
    def __init__(self, signal=0, reason=""):
        self.signal = signal
        self.reason = reason

    @classmethod
    def load(cls, data):
        if isinstance(data, dict):
            return cls(data.get("signal", 0), data.get("reason", ""))
        if isinstance(data, (list, tuple)) and len(data) >= 2:
            return cls(data[0], data[1])
        return cls(0, str(data))

    def __repr__(self):
        return "FrameExit(signal=%r, reason=%r)" % (self.signal, self.reason)


class Death(object):
    def __init__(self, player=None, death_type=""):
        self.player = player
        self.death_type = death_type


class Attack(object):
    def __init__(self, origin_player=None, target_player=None, weapon_name=""):
        self.origin_player = origin_player
        self.target_player = target_player
        self.weapon_name = weapon_name


class CommandOutputMessage(object):
    def __init__(self, success=True, message="", parameters=None, **kwargs):
        self.Success = success
        self.Message = message
        self.Parameters = list(parameters or [])
        for key, value in kwargs.items():
            setattr(self, key, value)

    @classmethod
    def from_dict(cls, dic):
        return cls(
            success=dic.get("success", dic.get("Success", True)),
            message=dic.get("message", dic.get("Message", "")),
            parameters=dic.get("parameters", dic.get("Parameters", [])),
        )


class Packet_CommandOutput(object):
    """命令执行结果（对齐 ToolDelta ``Packet_CommandOutput``）。

    同时支持属性访问（``resp.SuccessCount``）与字典访问（``resp["SuccessCount"]``），
    因为宿主 C 扩展原本返回的是 dict。
    """

    def __init__(self, success_count=0, output_messages=None, **kwargs):
        self.SuccessCount = int(success_count or 0)
        self.OutputMessages = list(output_messages or [])
        for key, value in kwargs.items():
            setattr(self, key, value)

    @classmethod
    def load(cls, data):
        if isinstance(data, Packet_CommandOutput):
            return data
        if not isinstance(data, dict):
            return cls(0, [])
        messages = []
        for item in data.get("OutputMessages", data.get("outputMessages", [])) or []:
            if isinstance(item, CommandOutputMessage):
                messages.append(item)
            elif isinstance(item, dict):
                messages.append(CommandOutputMessage.from_dict(item))
        return cls(
            data.get("SuccessCount", data.get("successCount", 0)),
            messages,
        )

    def get(self, key, default=None):
        return getattr(self, key, default)

    def __getitem__(self, key):
        return getattr(self, key)

    def __contains__(self, key):
        return hasattr(self, key)

    def __repr__(self):
        return "Packet_CommandOutput(SuccessCount=%r, OutputMessages=%r)" % (
            self.SuccessCount, self.OutputMessages)
