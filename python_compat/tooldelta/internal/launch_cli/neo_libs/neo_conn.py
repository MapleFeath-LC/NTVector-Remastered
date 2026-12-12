# -*- coding: utf-8 -*-
"""NeoLib 原生连接库的兼容占位。

插件可以 import 这些类型名；需要真实原生能力的调用会抛
``NotImplementedError``，不会被误判为模块缺失。
"""

import ctypes


class CBytes(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("len", ctypes.c_size_t)]


CInt = ctypes.c_int
CInt64 = ctypes.c_int64
CString = ctypes.c_char_p


class TranslateChunkNBT_return(ctypes.Structure):
    _fields_ = [
        ("data", ctypes.c_void_p),
        ("size", ctypes.c_size_t),
        ("error", ctypes.c_int),
    ]


def as_python_bytes(value):
    """把 CBytes / bytes 转成 Python bytes（占位实现）。"""
    if isinstance(value, (bytes, bytearray)):
        return bytes(value)
    if isinstance(value, CBytes):
        if not value.data:
            return b""
        return ctypes.string_at(value.data, value.len)
    return bytes(value)


def toByteCSlice(value):
    """把 Python bytes 包成 CBytes 视图。"""
    if isinstance(value, (bytes, bytearray)):
        buf = ctypes.create_string_buffer(bytes(value))
        return CBytes(ctypes.cast(buf, ctypes.c_void_p), len(value))
    return value


class LIB(object):
    """原生 NeoLib 句柄占位。"""

    def __init__(self, *args, **kwargs):
        raise NotImplementedError(
            "Vector 兼容层未实现 NeoLib LIB（需要 ToolDelta 原生注入）")
