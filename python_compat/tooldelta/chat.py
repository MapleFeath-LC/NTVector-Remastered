# -*- coding: utf-8 -*-
"""聊天事件对象（对齐 ToolDelta ``internal.types.Chat``）。"""


class Chat(object):
    def __init__(self, player=None, msg=""):
        if isinstance(player, str):
            from .player import Player
            player = Player(player)
        self.player = player
        self.msg = msg or ""

    def __repr__(self):
        name = getattr(self.player, "name", self.player)
        return "Chat(player=%r, msg=%r)" % (name, self.msg)
