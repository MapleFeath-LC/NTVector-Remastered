# -*- coding: utf-8 -*-
"""聊天栏菜单锁（对齐 ToolDelta ``tooldelta.utils.chatbar_lock``）。

菜单命令处理期间给玩家加锁，防止同一条菜单被重复触发；
重复触发时调用 ``warn_msg_cb`` 提示玩家并中止本次处理。
"""

chatbar_lock_list = []
"""当前被锁定聊天栏的玩家名列表。"""


class ChatbarLockError(Exception):
    """玩家重复进入聊天栏菜单时抛出；由线程管理器静默忽略。"""


class ChatbarLock(object):
    """``with ChatbarLock(player):`` / ``with ChatbarLock(player.name):``。"""

    def __init__(self, player, warn_msg_cb=None):
        if isinstance(player, str):
            self.player = player
        else:
            self.player = str(getattr(player, "name", "") or player)
        self.warn_msg_cb = warn_msg_cb

    def __enter__(self):
        if self.player in chatbar_lock_list:
            if self.warn_msg_cb is not None:
                try:
                    self.warn_msg_cb(self.player)
                except Exception:
                    pass
            raise ChatbarLockError(self.player)
        chatbar_lock_list.append(self.player)
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        try:
            chatbar_lock_list.remove(self.player)
        except ValueError:
            pass
        return False
