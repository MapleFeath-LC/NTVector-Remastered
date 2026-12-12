# -*- coding: utf-8 -*-
"""Vectorbuild ToolDelta 兼容框架。

命名：宿主把 **C 扩展** 注册成 ``sys.modules["tooldelta"]``（且早于 ``import init``），
所以 ``import tooldelta`` 永远拿到 C 扩展，本包因此叫 ``tooldelta_framework``。
**不要**把框架目录自身加进 ``sys.path`` —— 那会让 ``constants``/``utils``/``event_cbs``
变成顶层模块，并产生两份互不相通的注册表。

原生模块归属（取用见 ``_runtime``）：``engine`` 宿主自身能力 · ``tooldelta``
ToolDelta ``frame.py``/``game_utils.py`` 对齐层 + Vector 原生扩展 · ``prism``
prism-toolbox-bot ``game.*`` · ``neolib`` NeoLib C API。ToolDelta 语义的调用取
``native_module()``，只有 ``engine.message`` 这类宿主原始能力才取 ``engine_module()``。

两个 ``utils``：``tooldelta_framework.utils`` 是通用工具模块（``thread_func``/``sleep``）；
``game_utils.utils`` 是 GameUtils 单例（``getScore``/``getTarget`` …，也是 ``Plugin.utils``
绑定的对象）—— 为避免遮蔽模块名，包顶层不导出它。

模块地图：``_runtime`` 宿主句柄 · ``fmts`` 输出 · ``config`` 配置 · ``game_ctrl`` · ``game_utils`` ·
``chat`` · ``player`` · ``frame``（Plugin/ToolDelta/Listen*）· ``event_cbs`` · ``constants`` · ``utils``
"""

from ._runtime import string_types, integer_types  # noqa: F401
from .fmts import _Fmt, fmts
from .config import (
    ConfigError, ConfigValueError,
    PInt, NNInt, PFloat, NNFloat,
    AnyKeyValue, KeyGroup,
    cfg, get_plugin_config_and_version, upgrade_plugin_config,
)
from .game_ctrl import GameCtrl, game_ctrl
from .game_utils import GameUtils
from .chat import Chat
from .player import Player
from .frame import (
    Plugin, ToolDelta, Frame,
    ListenActive, _CompatFrame, _PluginGroupStub,
    _PluginEntry, plugin_entry,
    FrameExit, InternalBroadcast,
)

# 子模块导入：注意 utils 在这里是**通用工具模块**（见文件头说明）
from . import event_cbs
from . import constants
from . import utils
from .game_utils import utils as game_utils_singleton


__all__ = [
    "string_types", "integer_types",
    "fmts", "cfg", "constants", "event_cbs", "utils",
    "ConfigError", "ConfigValueError",
    "PInt", "NNInt", "PFloat", "NNFloat", "AnyKeyValue", "KeyGroup",
    "get_plugin_config_and_version", "upgrade_plugin_config",
    "GameCtrl", "game_ctrl", "GameUtils", "game_utils_singleton",
    "Chat", "Player",
    "Plugin", "ToolDelta", "Frame", "ListenActive", "plugin_entry",
    "FrameExit", "InternalBroadcast",
]


__version__ = "1.0.0"


# ---------------------------------------------------------------------------
# 与宿主接线：导入时把原生模块注入 game_ctrl / GameUtils 单例（放最后，此时所有
# 子模块已就绪）。宿主未注册原生模块时保持未接线，框架仍可导入 —— 便于跑单测。
# ---------------------------------------------------------------------------
game_ctrl.setup()
game_utils_singleton.setup()
