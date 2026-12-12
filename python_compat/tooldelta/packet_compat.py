# -*- coding: utf-8 -*-
"""把 engine 结构化事件的 snake_case 字段转成 ToolDelta 的包字典。

engine 的结构化事件形如 ``{packet_id, packet_name, payload, parsed, data, ...}``，
其中 ``data`` 用的是 Vector 内部命名（``position``/``nbt``/``data2``...）；
市场插件按 ToolDelta 的包字典写（``Position``/``NBTData``/``Message``...），
所以 ``ListenPacket`` 派发前要在这里做一次形状转换。
"""

from . import constants

_IDS = constants.PacketIDS

# TextPacket 里「正文 + 参数表」的类型（translation/popup/jukebox/command）
_TEXT_WITH_PARAMS = (2, 3, 4, 10)


def _read_varuint(buf, pos):
    """读 Bedrock 变长整数；返回 (值, 新位置)。"""
    result = 0
    shift = 0
    while pos < len(buf) and shift <= 35:
        byte = buf[pos]
        pos += 1
        result |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return result, pos
        shift += 7
    return result, pos


def _read_string(buf, pos):
    """读「varuint 长度 + UTF-8 字节」；越界时退化为空串。"""
    length, pos = _read_varuint(buf, pos)
    if length > 1 << 20 or pos + length > len(buf):
        return "", len(buf)
    return buf[pos:pos + length].decode("utf-8", "replace"), pos + length


def _text_parameters(payload):
    """从 Text 包原始载荷里取出 parameters（C++ 结构化事件没暴露这一项）。"""
    if not payload:
        return []
    try:
        buf = bytes(payload)
    except Exception:
        return []
    try:
        msg_type = buf[0]
        pos = 2  # type(u8) + needs_translation(u8)
        if msg_type in (1, 7, 8):
            _, pos = _read_string(buf, pos)
            _, pos = _read_string(buf, pos)
        elif msg_type in (0, 5, 6):
            _, pos = _read_string(buf, pos)
        elif msg_type in _TEXT_WITH_PARAMS:
            _, pos = _read_string(buf, pos)
            count, pos = _read_varuint(buf, pos)
            params = []
            for _ in range(min(count, 256)):
                value, pos = _read_string(buf, pos)
                params.append(value)
            return params
    except Exception:
        return []
    return []


def _block_actor_data(data):
    """BlockActorData -> ``{"Position": [x, y, z], "NBTData": dict}``。"""
    position = data.get("position") or {}
    if isinstance(position, dict):
        coords = [position.get("x", 0), position.get("y", 0), position.get("z", 0)]
    elif isinstance(position, (list, tuple)):
        coords = list(position)[:3]
    else:
        coords = [0, 0, 0]
    nbt = data.get("nbt")
    if nbt is not None and hasattr(nbt, "ToPython"):
        try:
            nbt = nbt.ToPython()
        except Exception:
            nbt = None
    if not isinstance(nbt, (dict, list)):
        nbt = {}
    result = {"Position": coords, "NBTData": nbt}
    root_name = data.get("root_name")
    if root_name:
        result["NBTDataRootName"] = str(root_name)
    return result


def _text(data, payload):
    """Text -> ToolDelta 的 ``{TextType, Message, Parameters, ...}``。"""
    try:
        msg_type = int(data.get("type", 0) or 0)
    except Exception:
        msg_type = 0
    message = data.get("data2") or ""
    if not message:
        message = data.get("data") or ""
    params = _text_parameters(payload) if msg_type in _TEXT_WITH_PARAMS else []
    return {
        "TextType": msg_type,
        "SourceName": data.get("data") or "",
        "Message": message,
        "Parameters": params,
        "XUID": "",
        "PlatformChatID": "",
        "FilteredMessage": data.get("system_message") or "",
    }


def _player_list(data):
    """PlayerList -> ``{ActionType, Entries, GrowthLevels}``。

    Vector 的结构化事件只解出 uuid/名字/XUID/平台号，皮肤未解析，
    因此 ``Skin`` 用空 dict 占位（依赖皮肤的插件会自行跳过）。
    """
    entries = []
    for entry in data.get("entries") or []:
        if not isinstance(entry, dict):
            continue
        uuid = entry.get("uuid") or b""
        if isinstance(uuid, (bytes, bytearray)):
            uuid = uuid.hex()
        entries.append({
            "UUID": uuid,
            "EntityUniqueID": entry.get("entity_unique_id", 0),
            "Username": entry.get("username", ""),
            "XUID": entry.get("xuid", ""),
            "PlatformChatID": entry.get("platform_chat_id", ""),
            "BuildPlatform": 0,
            "Skin": {},
        })
    return {
        "ActionType": data.get("action", 0),
        "Entries": entries,
        "GrowthLevels": [],
    }


def translate(packet_id, event):
    """返回派发给插件的数据；无转换规则时原样返回。"""
    if not isinstance(event, dict):
        return event
    data = event.get("data")
    if data is None:
        data = event
    if not isinstance(data, dict):
        return data
    if packet_id == _IDS.IDBlockActorData:
        return _block_actor_data(data)
    if packet_id == _IDS.IDText:
        return _text(data, event.get("payload"))
    if packet_id == _IDS.IDPlayerList:
        return _player_list(data)
    return data
