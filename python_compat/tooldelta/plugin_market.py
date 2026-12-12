# -*- coding: utf-8 -*-
"""插件市场客户端（对齐 ToolDelta ``tooldelta.plugin_market``，按需裁剪）。

真实 ToolDelta 的市场模块带有终端交互界面与异步下载器；Vector 侧只保留
市场插件实际用到的接口。网络源不可用时静默降级为空数据，避免拖住游戏线程；
真正的下载动作未实现，调用方会收到 ``NotImplementedError``。
"""

import json
import urllib.request
from urllib.parse import urlparse

from .constants.tooldelta_cli import PLUGIN_MARKET_SOURCE_OFFICIAL
from .plugin_load import PluginRegData

REMOTE_PLUGIN_DATA_DIR = "插件数据文件"
REMOTE_PLUGIN_CONFIG_DIR = "插件配置文件"

# 市场文件目录树：{"某目录": {"某文件": 文件大小}}
FILETREE = dict


def url_join(*urls):
    """拼接 URL 片段，去掉首尾多余的 ``/``（与真实 ToolDelta 一致）。"""
    return "/".join(str(url).strip("/") for url in urls).strip("/")


def _check_market_url(url):
    """市场源只允许 http/https，避免配置注入 file:// 读取本地文件。"""
    scheme = urlparse(str(url or "")).scheme.lower()
    if scheme not in ("http", "https"):
        raise ValueError("unsupported market url scheme: %r" % (scheme,))


def _urllib_get_json(url, timeout=5):
    _check_market_url(url)
    req = urllib.request.Request(
        url, headers={"User-Agent": "Vector/1.0 (ToolDelta compat)"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", "replace"))


def get_json_from_url(url, timeout=5):
    """读取市场 JSON；有 requests 时用它，抛错类型与真实 ToolDelta 对齐。"""
    _check_market_url(url)
    try:
        import requests
    except Exception:
        return _urllib_get_json(url, timeout)
    resp = requests.get(url, timeout=timeout)
    resp.raise_for_status()
    try:
        return resp.json()
    except ValueError as exc:
        raise requests.RequestException(
            "服务器返回了不正确的答复：%s" % (resp.text,)) from exc


class PluginsPackage(object):
    """插件整合包数据（对齐 ToolDelta ``plugin_load.PluginsPackage``）。"""

    def __init__(self, name="", pack_datas=None):
        pack_datas = pack_datas if isinstance(pack_datas, dict) else {}
        self.name = str(name or pack_datas.get("name", ""))
        self.author = pack_datas.get("author", "unknown")
        self.version = pack_datas.get("version", "0.0.0")
        self.description = pack_datas.get("description", "")
        self.plugin_ids = list(pack_datas.get("plugin-ids", []) or [])

    def __repr__(self):
        return "PluginsPackage(name=%r, version=%r)" % (self.name, self.version)


class PluginMarket(object):
    """插件市场类。"""

    def __init__(self):
        self._cached_market_tree = {}
        self._cached_plugins_id_map = {}
        self._cached_market_filetree = {}
        self.plugin_market_content_url = self._load_market_source()

    @staticmethod
    def _load_market_source():
        try:
            from . import cfg
            return cfg.get_cfg(
                "ToolDelta基本配置.json", {"插件市场源": str}
            )["插件市场源"]
        except Exception:
            return PLUGIN_MARKET_SOURCE_OFFICIAL

    def _fetch_json(self, *parts):
        return get_json_from_url(url_join(self.plugin_market_content_url, *parts))

    def get_market_tree(self):
        """市场概览（``SourceName`` / ``Greetings`` / ``MarketPlugins`` / ``Packages``）。"""
        if self._cached_market_tree:
            return self._cached_market_tree
        try:
            data = self._fetch_json("market_tree.json")
        except Exception:
            return {}
        if isinstance(data, dict):
            self._cached_market_tree = data
        return self._cached_market_tree

    def get_plugin_id_name_map(self):
        """插件 ID -> 插件名映射。"""
        if self._cached_plugins_id_map:
            return self._cached_plugins_id_map
        try:
            data = self._fetch_json("plugin_ids_map.json")
        except Exception:
            return {}
        if isinstance(data, dict):
            self._cached_plugins_id_map = data
        return self._cached_plugins_id_map

    def get_market_filetree(self):
        """市场文件目录树。"""
        if self._cached_market_filetree:
            return self._cached_market_filetree
        try:
            data = self._fetch_json("directory_tree.json")
        except Exception:
            return {}
        if isinstance(data, dict):
            self._cached_market_filetree = data
        return self._cached_market_filetree

    def get_plugin_filetree(self, plugin_name):
        """单个插件的目录树；没有该插件时返回空字典。"""
        tree = self.get_market_filetree().get(plugin_name)
        return tree if isinstance(tree, dict) else {}

    def get_plugin_data_from_market(self, plugin_id):
        """按插件 ID 取插件注册数据；失败返回 ``None``。"""
        plugin_name = self.get_plugin_id_name_map().get(plugin_id)
        if plugin_name is None:
            plugin_name = plugin_id
        try:
            datas = self._fetch_json(plugin_name, "datas.json")
        except Exception:
            return None
        if not isinstance(datas, dict):
            return None
        return PluginRegData(plugin_name, datas)

    def get_package_data_from_market(self, name):
        """按整合包名取整合包数据；失败返回 ``None``。"""
        try:
            datas = self._fetch_json(name, "datas.json")
        except Exception:
            return None
        if not isinstance(datas, dict):
            return None
        return PluginsPackage(name, datas)

    def download_plugin(self, plugin_data, with_pres=True, is_enabled=False):
        """下载插件（兼容层未实现）。"""
        raise NotImplementedError(
            "Vector 兼容层未实现在线下载插件，请手动把插件目录放入 scripts")

    def download_plugin_package(self, pack):
        """下载整合包（兼容层未实现）。"""
        raise NotImplementedError(
            "Vector 兼容层未实现在线下载整合包，请手动把插件目录放入 scripts")


market = PluginMarket()

__all__ = [
    "FILETREE",
    "PluginMarket",
    "PluginsPackage",
    "REMOTE_PLUGIN_CONFIG_DIR",
    "REMOTE_PLUGIN_DATA_DIR",
    "get_json_from_url",
    "market",
    "url_join",
]
