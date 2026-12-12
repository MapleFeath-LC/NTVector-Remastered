# -*- coding: utf-8 -*-
"""Vectorbuild ToolDelta 兼容框架 —— 共享运行时句柄。

集中做一次宿主模块查找，避免 ``fmts`` / ``game_ctrl`` / ``chat`` / ``player``
各写一份 try/except（缺模块时优雅降级，便于离线单测）。

归属：本框架里 **ToolDelta 语义**的调用取 :func:`native_module`（即 C 扩展
``tooldelta``）；只有 ``engine.message`` 这类**宿主原始能力**才取 :func:`engine_module`。

性能：:func:`_cached` 对**命中过**的模块做进程级缓存。``sys.modules.get`` 本身是
C 级字典查找（~40ns），但 ``fmts.print_inf`` 这类每行日志都查一次，缓存后可完全省掉。
找不到时不缓存，因此「宿主稍后注册模块」与离线单测依然成立。
"""

import sys

# Python 2/3 字符串类型兼容（原实现散落在多个模块，现统一从这里取）
if sys.version_info[0] < 3:  # pragma: no cover - 宿主是 Python 3.12
    string_types = (str, unicode)          # noqa: F821
    integer_types = (int, long)            # noqa: F821
else:
    string_types = (str,)
    integer_types = (int,)

# 命中过的模块句柄缓存（只缓存成功查找，失败仍走 sys.modules）
_module_cache = {}


def _cached(name):
    """取 sys.modules[name]，命中过则走缓存；不存在返回 None。"""
    mod = _module_cache.get(name)
    if mod is not None:
        return mod
    mod = sys.modules.get(name)
    if mod is not None:
        _module_cache[name] = mod
    return mod


def reset_cache():
    """清空模块缓存。仅供测试使用（模拟「宿主刚注册模块」的时序）。"""
    _module_cache.clear()


def get_module(name):
    """按名字取任意已注册模块（未注册返回 None）。"""
    return _cached(name)


def engine_module():
    """宿主原生 ``engine`` 模块（宿主自身能力）；未注册时返回 None。"""
    return _cached("engine")


def native_module():
    """宿主原生 ``tooldelta`` C 扩展（ToolDelta 对齐层 + Vector 原生扩展）。"""
    return _cached("tooldelta")


def prism_module():
    """宿主原生的 ``prism`` 模块（宿主未注册时返回 None）。"""
    return _cached("prism")

