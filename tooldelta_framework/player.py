# -*- coding: utf-8 -*-
"""玩家句柄（对齐 ToolDelta ``frame.Player``）。

``game_ctrl`` 的一层薄封装，让插件能用 ``player.send_cmd(...)`` /
``player.get_score(...)`` 的对象风格操作指定玩家。
"""

from ._runtime import native_module


class Player(object):
    def __init__(self, name, game_ctrl_inst=None):
        self.name = name
        if game_ctrl_inst is None:
            # 延迟导入：player 与 game_ctrl 互相引用，模块级导入会成环
            from .game_ctrl import game_ctrl as _default_ctrl
            game_ctrl_inst = _default_ctrl
        self.game_ctrl = game_ctrl_inst

    def send_cmd(self, cmd):
        return self.game_ctrl.sendcmd(cmd)

    def send_say(self, msg):
        return self.game_ctrl.say(msg)

    def get_pos(self):
        return self.game_ctrl.get_player_pos(self.name)

    def get_all_players(self):
        return self.game_ctrl.allplayers()

    def get_score(self, score_name):
        # tooldelta.getScore 的规范参数顺序是 (scb_name, target)
        td = native_module()
        if td is not None and hasattr(td, "getScore"):
            return td.getScore(score_name, self.name)
        return 0

    def __repr__(self):
        return "Player(%s)" % self.name
