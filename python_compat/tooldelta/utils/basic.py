# -*- coding: utf-8 -*-
"""基础转换函数（对齐 ToolDelta ``utils.basic``）。"""

import re

_COLOR_RE = re.compile(r"\u00a7[0-9a-fk-orA-FK-OR]")


def to_plain_name(name):
    """去掉 Minecraft 颜色代码。"""
    if not isinstance(name, str):
        return name
    return _COLOR_RE.sub("", name)


def to_player_selector(name):
    """把玩家名转成目标选择器。"""
    if isinstance(name, str) and name.startswith("@"):
        return name
    return '"%s"' % name


def try_int(value, default=0):
    try:
        return int(value)
    except (TypeError, ValueError):
        return default


def try_convert(value, converter, default=None):
    try:
        return converter(value)
    except (TypeError, ValueError):
        return default


def create_result_cb(func):
    """把回调包装成 (success, result) 风格。"""
    def _cb(*args, **kwargs):
        try:
            return True, func(*args, **kwargs)
        except Exception as err:
            return False, err
    return _cb
