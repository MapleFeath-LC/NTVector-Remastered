# -*- coding: utf-8 -*-
"""``tooldelta.constants.tooldelta_cli``（按市场插件实际需要裁剪）。

市场插件会直接从这里导入 ``TDSPECIFIC_MIRROR`` 拼接下载地址；其余常量
一并保留名称，避免 ``from ... import`` 失败。
"""

from pathlib import Path

from . import (
    PLUGIN_TYPE_MAPPING,
    TOOLDELTA_CLASSIC_PLUGIN_PATH,
    TOOLDELTA_PLUGIN_CFG_DIR,
    TOOLDELTA_PLUGIN_DATA_DIR,
)

TOOLDELTA_PLUGIN_PATH = TOOLDELTA_CLASSIC_PLUGIN_PATH.parent
TOOLDELTA_SYSTEM_PATH = Path("tooldelta")
TOOLDELTA_BIN_PATH = TOOLDELTA_SYSTEM_PATH / "bin"

TOOLDELTA_LOGO = "ToolDelta"
TOOLDELTA_LOGO_witout_colors = TOOLDELTA_LOGO
TOOLDELTA_LOGO_mode = [[0, TOOLDELTA_LOGO]]

FBLIKE_APIS = ["%s/api/phoenix/login", "%s/api/new", "%s"]
AUTH_SERVERS = []

ALL_AVAILABLE_GITHUB_MIRRORS = (
    "https://ghproxy.net",
    "https://ghfast.top",
    "https://gh-proxy.com",
    "https://github.tooldelta.top",
)

TDSPECIFIC_MIRROR = "https://github.tooldelta.top"
TDSPECIFIC_GITHUB_DOWNLOAD_URL = (
    TDSPECIFIC_MIRROR + "/https://raw.githubusercontent.com"
)
TDREPO_URL = (
    TDSPECIFIC_MIRROR + "/https://api.github.com/repos/ToolDelta-Basic/ToolDelta"
)
TDDEPENDENCY_REPO_RAW = "ToolDelta-Basic/DependencyLibrary"
TDDEPENDENCY_REPO = "https://raw.githubusercontent.com/" + TDDEPENDENCY_REPO_RAW

PLUGIN_MARKET_SOURCE_OFFICIAL = "https://pm.tooldelta.top"

INTERNAL_LISTEN_PACKETS = set()
