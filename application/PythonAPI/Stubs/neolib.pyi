"""Vector 的 `neolib` Python 模块（C API，定义在 Python/py_neolib.cpp）。

neolib bridge：omega_* 能力位、send_* 发包、listen_* 订阅、get_* 查询、free_mem。

第 83 轮：移除 omega 的「连接与生命周期」函数族。
第 84 轮：移除整套「拉式事件队列」（event_poll / omit_event / consume_* 以及
listen_player_change / listen_command_block / consume_mc_*）。事件统一由 engine
推送：on_text / on_player_list / on_command_output / on_any_packet。
Vector 自带游戏连接，本进程即为接入点。
"""
from collections.abc import Sequence
from typing import Any

# ---- Omega 能力位 ----
def omega_api_version() -> int: ...

# ---- 发送命令 / 包 ----
def send_websocket_command_need_response(*args: Any, **kwargs: Any) -> Any: ...
def send_player_command_need_response(*args: Any, **kwargs: Any) -> Any: ...
def send_websocket_command_omit_response(*args: Any, **kwargs: Any) -> Any: ...
def send_player_command_omit_response(*args: Any, **kwargs: Any) -> Any: ...
def send_wo_command(*args: Any, **kwargs: Any) -> Any: ...
def send_game_packet(*args: Any, **kwargs: Any) -> Any: ...
def send_json_game_packet(*args: Any, **kwargs: Any) -> Any: ...
def send_msgpack_game_packet(*args: Any, **kwargs: Any) -> Any: ...
def send_custom_game_packet(*args: Any, **kwargs: Any) -> Any: ...
def send_bytes_game_packet(*args: Any, **kwargs: Any) -> Any: ...
def send_settings_command(*args: Any, **kwargs: Any) -> Any: ...
def send_py_rpc_command(*args: Any, **kwargs: Any) -> Any: ...

# ---- 监听 / 消费 ----
def listen_all_packets(*args: Any, **kwargs: Any) -> Any: ...
def reset_listen_packets_status(*args: Any, **kwargs: Any) -> Any: ...
def get_packet_name_id_mapping(*args: Any, **kwargs: Any) -> Any: ...
def listen_chat(*args: Any, **kwargs: Any) -> Any: ...
def set_packet_filter_mode(*args: Any, **kwargs: Any) -> Any: ...

# ---- 查询 ----
def get_client_maintained_bot_basic_info(*args: Any, **kwargs: Any) -> Any: ...
def get_client_maintained_extend_info(*args: Any, **kwargs: Any) -> Any: ...
def add_gplayer_using_count(*args: Any, **kwargs: Any) -> Any: ...
def force_release_bind_player(*args: Any, **kwargs: Any) -> Any: ...
def get_all_online_players(*args: Any, **kwargs: Any) -> Any: ...
def get_player_by_name(*args: Any, **kwargs: Any) -> Any: ...
def get_player_by_uuid(*args: Any, **kwargs: Any) -> Any: ...
def get_block_runtime_id(*args: Any, **kwargs: Any) -> Any: ...

# ---- 动作 ----
def use_hotbar_item(*args: Any, **kwargs: Any) -> Any: ...
def rename_item_with_anvil(*args: Any, **kwargs: Any) -> Any: ...
def drop_item_from_hot_bar(*args: Any, **kwargs: Any) -> Any: ...
def place_command_block(*args: Any, **kwargs: Any) -> Any: ...

# ---- 缓存 / NBT ----
def translate_chunk_nbt(*args: Any, **kwargs: Any) -> Any: ...

# ---- 内存 ----
def free_mem(ptr: Any) -> None:
    """释放本模块返回的 C 内存（strdup/dup_bytes 产出物）。"""
    ...

# ---- auto-generated: C-side functions not hand-declared (see _gen_pyi_gaps.py) ----
def get_block_entity_nbt(x: Any, y: Any, z: Any, timeout_ms: Any) -> Any: ...  # -> str|None
def get_block_position(runtime_id: Any) -> Any: ...  # -> str|None
def get_block_runtime_id_by_block_pos(x: Any, y: Any, z: Any) -> Any: ...  # -> int
def get_block_runtime_id_by_legacy(legacy_id: Any) -> Any: ...  # -> int
def get_block_runtime_id_by_name(block_name: Any) -> Any: ...  # -> int
def get_client_entity_unique_id() -> Any: ...  # -> str|None
def get_client_game_mode() -> Any: ...  # -> int
def get_client_is_flying() -> Any: ...  # -> int
def get_client_is_op() -> Any: ...  # -> int  (-1=尚未同步/未知, 0=无 OP, 1=有 OP)
def get_client_runtime_id() -> Any: ...  # -> int
def get_client_version() -> Any: ...  # -> int
def get_entity_hp(entity_unique_id: Any) -> Any: ...  # -> float
def get_entity_lif(entity_unique_id: Any) -> Any: ...  # -> int
def get_entity_pos(entity_unique_id: Any) -> Any: ...  # -> str|None
def get_entity_rot(entity_unique_id: Any) -> Any: ...  # -> str|None
def get_entity_runtime_id_by_uuid(entity_unique_id: Any) -> Any: ...  # -> int
def get_entity_unique_id(runtime_id: Any) -> Any: ...  # -> str|None
def get_game_setting(key: Any) -> Any: ...  # -> str|None
def get_player_air() -> Any: ...  # -> int
def get_player_health() -> Any: ...  # -> float
def get_player_is_creative() -> Any: ...  # -> int
def get_player_is_sneaking() -> Any: ...  # -> int
def get_player_is_sprinting() -> Any: ...  # -> int
def get_player_on_ground() -> Any: ...  # -> int
def get_player_pitch() -> Any: ...  # -> float
def get_player_pos() -> Any: ...  # -> str|None
def get_player_rot() -> Any: ...  # -> str|None
def get_player_yaw() -> Any: ...  # -> float
def get_setting_from_server(key: Any) -> Any: ...  # -> str|None
def get_structure_request_pending_count() -> Any: ...  # -> int
def neo_complete_command_output(retriever_id: Any, cmd_output_json: Any) -> Any: ...  # -> Any
def player_uuid(uuid_str: Any) -> Any: ...  # -> str|None
def player_xuid(uuid_str: Any) -> Any: ...  # -> str|None
def request_structure(x: Any, y: Any, z: Any, size_x: Any, size_y: Any, size_z: Any, structure_name: Any, timeout_ms: Any) -> Any: ...  # -> str|None

# ---- M48：方块 NBT 写入器（FFM `nbt_assigner` 的对等物）----
# 协议里没有「写方块 NBT」的包，可行路径只有 56 / 78 / 90 / 125 / 306 / replaceitem / setblock。
# 全组返回契约：失败也返回 JSON（{"success":false,"error":...}）；只有内存分配失败才返回 None。
def block_nbt_schema(block_name: str) -> str:
    """查方块的方块实体 schema（类别 / 实体 id / 标量字段表），构造 NBT 前自检类型用。"""
    ...
def write_block_actor_nbt(x: int, y: int, z: int, nbt_json: str, block_name: str | None = ...) -> str:
    """BlockActorData(56)：通用主路径（告示牌文本 / 容器名 / 展示框物品…）。

    block_name 省略时走通用推断（number 一律 Int/Double，不注入 id）。
    """
    ...
def update_structure_block(x: int, y: int, z: int, nbt_json: str) -> str:
    """StructureBlockUpdate(90)：键名与结构方块 NBT 同名（structureName / dataField / ...）。"""
    ...
def update_lectern(x: int, y: int, z: int, page: int, page_count: int) -> str:
    """LecternUpdate(125)。page/page_count 由 C++ 侧夹到 0..255。"""
    ...
def toggle_crafter_slot(x: int, y: int, z: int, slot: int, disabled: int) -> str:
    """PlayerToggleCrafterSlotRequest(306)：禁用/启用合成器某槽（slot 必须 0..8）。"""
    ...
def write_container_items(x: int, y: int, z: int, items_json: str) -> str:
    """容器内容：走 `replaceitem block <pos> slot.container <n> ...`。

    items_json 形如 [{"slot":0,"name":"minecraft:stone","count":1,"damage":0}, ...]
    """
    ...
def place_nbt_block(x: int, y: int, z: int, block_name: str, block_states: str | None = ...,
                    nbt_json: str | None = ..., verify: int = ..., timeout_ms: int = ...) -> str:
    """一站式：setblock 放方块 -> 按类别选包写 NBT -> 可选 M47 回读校验。

    verify != 0 时用 132/133 读回 1x1x1 并逐字段比对，返回 {"verified":bool,"mismatches":[...]}。
    """
    ...


# ---- 子区块缓存速查：本地 hash（不发包）----
# 语义统一：0 = 该坐标确定是空气；>0 = 服务端 palette 的方块 hash；
# None = 未知（该子区块没缓存 / 只有 partial 条目），调用方不得当成空气。
def try_get_block_hash(x: int, y: int, z: int) -> int | None:
    """单格查缓存 hash。内部会取一次全局锁 + 线性扫，几十万格逐格调不划算。"""
    ...
def try_get_block_hash_batch(coords: Sequence[Any]) -> list[int | None] | None:
    """批量查缓存 hash：按 16³ 分组、每组一次锁，比逐格调快一个量级。

    coords 收两种形状：[(x,y,z), ...] 或扁平 [x,y,z, x,y,z, ...]。
    """
    ...
def block_hash_by_name_and_states(block_name: str, states_json: str | None = ...) -> int | None:
    """按名字 + 状态查 palette hash（本地注册表，不发包）。

    states_json 省略时按名字取第一条；"" / "{}" 是真实空状态，要求精确匹配。
    配合 try_get_block_hash_batch 做「这格已经是目标方块了吗」的判定。
    """
    ...

# ---- 服务端 TPS（客户端侧窗口统计）----
def get_server_tps() -> dict[str, Any]:
    """{ready, instant, window, ewma, min, max, mspt, avg_1m, avg_5m, avg_10m}。

    ready=False 时窗口还没算出来，别拿 instant 当稳定值做限速决策。
    avg_* 各自是 {ready, tps, mspt}。mspt 在 window<=0 时给 -1.0（不是 0）。
    """
    ...
def get_server_mspt() -> float:
    """MSPT = 1000/window，下限 25ms；窗口未算出返回 -1.0。"""
    ...
# ---- SetActorData(39)：实体元数据查询 ----
# 数据源：CallbackManager::onSetActorData -> ActorDataStore（按 runtime_id **累计**，
# 因为 39 号包是增量下发，一次只带变化的键）。
def has_actor_data(runtime_id: int) -> bool:
    """该 runtime_id 是否已收到过 SetActorData（有元数据记录）。"""
    ...
def get_actor_data_flag(runtime_id: int, key: int = ..., bit: int = ...) -> bool:
    """读实体旗标位。key=0(Flags) / bit 取 EntityDataFlag*（1=sneaking，3=sprinting…）。

    键不存在或该位为 0 都返回 False —— 与 neomega EntityMetadata.Flag 同口径。
    """
    ...
def get_actor_data_number(runtime_id: int, key: int) -> float:
    """读标量元数据（Byte/Int16/Int32/Int64/Float32）。键不存在返回 0.0。"""
    ...
def get_actor_data_string(runtime_id: int, key: int) -> Any:
    """读 String 元数据；CompoundTag 键返回其 Json 紧凑串；其它类型或无记录返回 None。"""
    ...
