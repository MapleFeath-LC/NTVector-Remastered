import json
import os
import re
from pathlib import Path
from typing import Any
from io import TextIOWrapper

from ..constants import TOOLDELTA_PLUGIN_DATA_DIR
from .safe_writer import safe_write

PathLike = str | os.PathLike[str]
_DATA_DIR = Path(TOOLDELTA_PLUGIN_DATA_DIR)


def _resolve_plugin_path(plugin_name: str, file: str) -> Path:
    """``plugin_data/<插件>/<文件名>.json`` 的安全路径。

    两个入参都可能来自插件代码（进而来自第三方数据），原实现直接拼接：
      - 绝对路径（``/etc/x``、``C:\\x``）会让 ``/`` 与 ``join`` 落到任意位置；
      - ``..`` 段可越出 plugin_data，读写任意 ``*.json``。
    这里只放行「不含 ``..`` 的相对段」，并再次确认规范化后仍在插件目录内。
    """
    name = str(plugin_name)
    stem = str(file)
    if stem.endswith(".json"):
        stem = stem[:-5]
    for raw in (name, stem):
        if not raw or raw in (".", "..") or os.path.isabs(raw) or ":" in raw:
            raise ValueError(f"invalid plugin data name: {raw!r}")
        if any(seg in ("", ".", "..") for seg in re.split(r"[\\/]", raw)):
            raise ValueError(f"invalid plugin data name: {raw!r}")

    plugin_dir = _DATA_DIR / name
    filepath = plugin_dir / f"{stem}.json"
    # 规范化后复核：大小写按平台口径统一（Windows 不区分），确保没有跳出插件目录。
    root = os.path.normcase(os.path.abspath(str(plugin_dir)))
    full = os.path.normcase(os.path.abspath(str(filepath)))
    if full != root and not full.startswith(root + os.sep):
        raise ValueError(f"plugin data path escapes plugin dir: {file!r}")
    return filepath


def safe_json_dump(obj: Any, filepath: PathLike, indent=2) -> None:
    """将一个 json 对象写入一个文件，会自动关闭文件读写接口.

    Args:
        obj (str | dict | list): JSON 对象
        fp (Any): open(...) 打开的文件读写口 或 文件路径
    """
    safe_write(filepath, obj, indent=indent)


def safe_json_load(fp: TextIOWrapper | str) -> Any:
    """从一个文件读取 json 对象，会自动关闭文件读写接口.

    Args:
        fp (TextIOWrapper | str): open(...) 打开的文件读写口 或文件路径

    Returns:
        dict | list: JSON 对象
    """
    if isinstance(fp, str):
        with open(fp, encoding="utf-8") as file:
            return json.load(file)
    with fp as file:
        return json.load(file)


class DataReadError(json.JSONDecodeError):
    """读取数据时发生错误"""


def read_from_plugin(plugin_name: str, file: str, default: dict | None = None) -> Any:
    """从插件数据文件夹读取一个 json 文件，会自动创建文件夹和文件.

    Args:
        plugin_name (str): 插件名
        file (str): 文件名
        default (dict, optional): 默认值，若文件不存在则会写入这个默认值

    Raises:
        DataReadError: 读取数据时发生错误
        err: 读取文件路径时发生错误

    Returns:
        dict | list: JSON 对象
    """
    if file.endswith(".json"):
        file = file[:-5]
    filepath = _resolve_plugin_path(plugin_name, file)
    filepath.parent.mkdir(exist_ok=True, parents=True)
    try:
        if default is not None and not filepath.is_file():
            safe_json_dump(default, filepath)
            return default
        with open(filepath, encoding="utf-8") as f:
            res = safe_json_load(f)
        return res
    except json.JSONDecodeError as err:
        # 判断是否有 msg.doc.pos 属性
        raise DataReadError(err.msg, err.doc, err.pos)


def write_to_plugin(plugin_name: str, file: str, obj: Any, indent=4) -> None:
    """将一个 json 对象写入插件数据文件夹，会自动创建文件夹和文件.

    Args:
        plugin_name (str): 插件名
        file (str): 文件名
        obj (str | dict[Any, Any] | list[Any]): JSON 对象
    """
    filepath = _resolve_plugin_path(plugin_name, file)
    filepath.parent.mkdir(exist_ok=True, parents=True)
    safe_json_dump(obj, filepath, indent=indent)
