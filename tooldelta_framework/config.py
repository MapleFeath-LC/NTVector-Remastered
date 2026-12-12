# -*- coding: utf-8 -*-
"""插件配置读取（对齐 ToolDelta ``tooldelta.config`` 的简化实现）。

提供带约束标记的配置值类型（PInt / NNInt / PFloat / NNFloat / AnyKeyValue /
KeyGroup）、全局 ``cfg`` 单例，以及 ``get_plugin_config_and_version`` 入口。
"""

import json
import os


class ConfigError(Exception):
    pass


class ConfigValueError(ConfigError):
    pass


class PInt(int):
    """正整数标记类型（min/max 仅作为 schema 元信息保留）。"""

    def __new__(cls, value, name="", **kwargs):
        return super(PInt, cls).__new__(cls, value)

    def __init__(self, value, name="", **kwargs):
        self.name = name
        self.min_val = kwargs.get("min_val", None)
        self.max_val = kwargs.get("max_val", None)
        super(PInt, self).__init__()


class NNInt(int):
    """非负整数标记类型。"""

    def __new__(cls, value, name="", **kwargs):
        return super(NNInt, cls).__new__(cls, value)

    def __init__(self, value, name="", **kwargs):
        self.name = name
        self.min_val = kwargs.get("min_val", 0)
        super(NNInt, self).__init__()


class PFloat(float):
    """正浮点标记类型。"""

    def __new__(cls, value, name="", **kwargs):
        return super(PFloat, cls).__new__(cls, value)

    def __init__(self, value, name="", **kwargs):
        self.name = name
        self.min_val = kwargs.get("min_val", None)
        self.max_val = kwargs.get("max_val", None)
        super(PFloat, self).__init__()


class NNFloat(float):
    """非负浮点标记类型。"""

    def __new__(cls, value, name="", **kwargs):
        return super(NNFloat, cls).__new__(cls, value)

    def __init__(self, value, name="", **kwargs):
        self.name = name
        self.min_val = kwargs.get("min_val", 0)
        super(NNFloat, self).__init__()


class AnyKeyValue(object):
    """任意键值项（schema 占位）。"""

    def __init__(self, value, name="", **kwargs):
        self.value = value
        self.name = name


class KeyGroup(object):
    """配置分组（schema 占位）。"""

    def __init__(self, name, description=""):
        self.name = name
        self.description = description
        self.options = []

    def add_option(self, opt):
        self.options.append(opt)


class _Config(object):
    """极简配置容器（dict 语义 + 属性风格访问）。"""

    def __init__(self):
        self._data = {}

    def get(self, key, default=None):
        return self._data.get(key, default)

    def set(self, key, value):
        self._data[key] = value

    def has_key(self, key):
        return key in self._data

    def keys(self):
        return self._data.keys()

    def __getitem__(self, key):
        return self._data[key]

    def __setitem__(self, key, value):
        self._data[key] = value

    def __contains__(self, key):
        return key in self._data

    def __len__(self):
        return len(self._data)

    def __iter__(self):
        return iter(self._data)

    def items(self):
        return self._data.items()

    def values(self):
        return self._data.values()


cfg = _Config()


def get_plugin_config_and_version(plugin_entry):
    """读取 ``plugins/<plugin_name>/config.json`` 并与全局 cfg 合并，返回 (cfg, version)。"""
    plugin_name = getattr(plugin_entry, "plugin_name", "unknown")
    version = getattr(plugin_entry, "version", "0.0.0")
    config_file = os.path.join("plugins", plugin_name, "config.json")
    if os.path.exists(config_file):
        try:
            with open(config_file, "r") as f:
                data = json.load(f)
            cfg._data.update(data)
        except Exception:
            # 配置损坏不应导致插件加载失败：保持已有 cfg 内容
            pass
    return cfg, version


def upgrade_plugin_config(plugin_entry, schema):
    """配置迁移钩子（占位，当前无操作）。"""
    return None
