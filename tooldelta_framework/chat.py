# -*- coding: utf-8 -*-
"""聊天发送（对齐 ToolDelta ``frame.Chat``）。

维护本地 ``chat_history`` 便于插件自查；发送走宿主模块：
``send`` -> ``engine.message``（宿主原始能力），``whisper`` -> ``tooldelta.say_to``。
"""

from ._runtime import engine_module, native_module


class Chat(object):
    def __init__(self):
        self.chat_history = []

    def send(self, msg):
        """广播一条聊天消息。"""
        eng = engine_module()
        if eng is not None and hasattr(eng, "message"):
            eng.message(str(msg))
        self.chat_history.append(str(msg))

    def whisper(self, target, msg):
        """私聊指定玩家。"""
        td = native_module()
        if td is not None and hasattr(td, "say_to"):
            td.say_to(target, str(msg))
        self.chat_history.append("/w " + target + " " + str(msg))
