# -*- coding: utf-8 -*-
"""命令行参数解析（对齐 ToolDelta ``utils.sys_args``）。"""

import sys


def sys_args_to_dict(argv=None):
    """把 ``["-flag", "key=value"]`` 解析成 dict。"""
    if argv is None:
        argv = sys.argv[1:]
    result = {}
    for item in argv:
        if item.startswith("-"):
            result[item] = True
        elif "=" in item:
            key, value = item.split("=", 1)
            result[key] = value
        else:
            result[item] = True
    return result


def get_sys_args():
    return sys_args_to_dict()
