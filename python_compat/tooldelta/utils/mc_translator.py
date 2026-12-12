# -*- coding: utf-8 -*-
"""MC 文本翻译占位实现。

Vector 未内置语言文件，``translate`` 在找不到键时原样返回，
保证插件逻辑不因翻译缺失而中断。
"""

_pool = {}


def init_pool(path=None):
    """初始化翻译池（可选）。"""
    global _pool
    if isinstance(path, dict):
        _pool = dict(path)
    return _pool


def ensure_inited():
    return None


def split_color_and_key(key_with_color):
    color = ""
    key = key_with_color
    while key and key[0] == "\u00a7" and len(key) > 1:
        color += key[:2]
        key = key[2:]
    return color, key


def translate(key, args=None, translate_args=True):
    text = _pool.get(key)
    if text is None:
        return key
    if args and translate_args:
        try:
            return text.format(*args)
        except Exception:
            return text
    return text
