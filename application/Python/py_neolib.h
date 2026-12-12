#pragma once
#include <Python.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
    PyMODINIT_FUNC PyInit_neolib(void);
    void initneolib(void);

    /* engine 侧调用：把从 PlayerList 包解析出的玩家信息写入 neolib 内部状态（新 v2 签名，支持 uuid/xuid/entity_unique_id） */
    void neolib_update_player_list(int32_t count,
                                   const char** names,
                                   const int64_t* runtime_ids,
                                   const char** uuids,
                                   const char** xuids,
                                   const int64_t* entity_unique_ids);

    /* 兼容旧 engine 调用：只有 names + runtime_ids 的简单接口 */
    void neolib_update_player_list_simple(int32_t count,
                                          const char** names,
                                          const int64_t* runtime_ids);

    /* engine 侧调用：当玩家离开时，按 uuid 标记离线 */
    void neolib_notify_player_leave(const char* uuid);

    /* engine 侧调用：收到命令响应时，写入 neolib 内部的命令响应队列（会触发事件） */
    void neolib_notify_command_response(const char* retriever_id, const char* output_json);

    /* engine 侧调用：收到玩家聊天消息，写入消费队列（会触发 Chat 事件） */
    void neolib_notify_chat_message(const char* player, const char* msg);

    /* engine 侧调用：写入玩家变化（"enter" / "leave" 等 JSON 字符串），会触发 PlayerChange 事件 */
    void neolib_notify_player_change(const char* action_json);

    /* ===== New notification functions for enhanced protocol ===== */

    /* Chunk radius updated notification */
    void neolib_notify_chunk_radius_updated(int32_t radius);

    /* Dimension change notification */
    void neolib_notify_dimension_changed(uint8_t mode, bool reset_inventory, double x, double y, double z);

    /* Entity spawn notification */
    void neolib_notify_entity_spawn(int64_t entity_unique_id, int64_t entity_runtime_id, const char* entity_type);

    /* Entity despawn notification */
    void neolib_notify_entity_despawn(int64_t entity_unique_id);

    /* Token refresh notification */
    void neolib_notify_token_refresh(const char* new_token);

    /* 玩家死亡/重生通知（PyRpc/ModEventS2C/OnPlayerDie，C++ 原生解析后调用）。
     * died != 0 → 触发 on_player_die；0 → 触发 on_player_respawn。
     * player 为玩家名（未知时传空串），entity_unique_id 为玩家实体唯一 ID。 */
    void neolib_notify_player_die(const char* player, int64_t entity_unique_id, uint8_t died);

#ifdef __cplusplus
}
#endif
