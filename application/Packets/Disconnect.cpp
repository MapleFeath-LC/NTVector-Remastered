#include "Disconnect.h"
#include "Crypto/BitRotate.h"   // bits::zigzag_decode32
#include "Logger.h"
#include <sstream>
#include <iomanip>
#include <string>

namespace {

// ZigZag 解码（编码的逆）：v = (n >> 1) ^ -(n & 1)。
// 写侧 BinaryWriter::int_to_varint 会做 zigzag，而读侧 varint_to_int 只做纯 LEB128 累加、
// 不解 zigzag，故标 zigzag32 的字段读回来必须补这一步（bad_packet 90 编码为 b4 01 -> 180）。
// n 取无符号，保证 >> 是逻辑右移。
// 收敛到 bits::zigzag_decode32（原本与 Crypto/BinaryReader 等四处同义）。
inline int ZigZagDecode32(uint32_t v) { return bits::zigzag_decode32(v); }

// DisconnectFailReason 名称表：下标即协议编号 0..121（连续无缺口）。
// 与 tools/minecraft-data_1.21.120_protocol.json 的 DisconnectFailReason 逐项一致，
// 协议表更新时请同步此表。
const char* const kReasonNames[] = {
    "unknown",
    "cant_connect_no_internet",
    "no_permissions",
    "unrecoverable_error",
    "third_party_blocked",
    "third_party_no_internet",
    "third_party_bad_ip",
    "third_party_no_server_or_server_locked",
    "version_mismatch",
    "skin_issue",
    "invite_session_not_found",
    "edu_level_settings_missing",
    "local_server_not_found",
    "legacy_disconnect",
    "user_leave_game_attempted",
    "platform_locked_skins_error",
    "realms_world_unassigned",
    "realms_server_cant_connect",
    "realms_server_hidden",
    "realms_server_disabled_beta",
    "realms_server_disabled",
    "cross_platform_disallowed",
    "cant_connect",
    "session_not_found",
    "client_settings_incompatible_with_server",
    "server_full",
    "invalid_platform_skin",
    "edition_version_mismatch",
    "edition_mismatch",
    "level_newer_than_exe_version",
    "no_fail_occurred",
    "banned_skin",
    "timeout",
    "server_not_found",
    "outdated_server",
    "outdated_client",
    "no_premium_platform",
    "multiplayer_disabled",
    "no_wifi",
    "world_corruption",
    "no_reason",
    "disconnected",
    "invalid_player",
    "logged_in_other_location",
    "server_id_conflict",
    "not_allowed",
    "not_authenticated",
    "invalid_tenant",
    "unknown_packet",
    "unexpected_packet",
    "invalid_command_request_packet",
    "host_suspended",
    "login_packet_no_request",
    "login_packet_no_cert",
    "missing_client",
    "kicked",
    "kicked_for_exploit",
    "kicked_for_idle",
    "resource_pack_problem",
    "incompatible_pack",
    "out_of_storage",
    "invalid_level",
    "disconnect_packet_deprecated",
    "block_mismatch",
    "invalid_heights",
    "invalid_widths",
    "connection_lost",
    "zombie_connection",
    "shutdown",
    "reason_not_set",
    "loading_state_timeout",
    "resource_pack_loading_failed",
    "searching_for_session_loading_screen_failed",
    "conn_protocol_version",
    "subsystem_status_error",
    "empty_auth_from_discovery",
    "empty_url_from_discovery",
    "expired_auth_from_discovery",
    "unknown_signal_service_sign_in_failure",
    "xbl_join_lobby_failure",
    "unspecified_client_instance_disconnection",
    "conn_session_not_found",
    "conn_create_peer_connection",
    "conn_ice",
    "conn_connect_request",
    "conn_connect_response",
    "conn_negotiation_timeout",
    "conn_inactivity_timeout",
    "stale_connection_being_replaced",
    "realms_session_not_found",
    "bad_packet",
    "conn_failed_to_create_offer",
    "conn_failed_to_create_answer",
    "conn_failed_to_set_local_description",
    "conn_failed_to_set_remote_description",
    "conn_negotiation_timeout_waiting_for_response",
    "conn_negotiation_timeout_waiting_for_accept",
    "conn_incoming_connection_ignored",
    "conn_signaling_parsing_failure",
    "conn_signaling_unknown_error",
    "conn_signaling_unicast_delivery_failed",
    "conn_signaling_broadcast_delivery_failed",
    "conn_signaling_generic_delivery_failed",
    "editor_mismatch_editor_world",
    "editor_mismatch_vanilla_world",
    "world_transfer_not_primary_client",
    "server_shutdown",
    "game_setup_cancelled",
    "game_setup_failed",
    "no_venue",
    "conn_signalling_sign_in_failed",
    "session_access_denied",
    "service_sign_in_issue",
    "conn_no_signaling_channel",
    "conn_not_logged_in",
    "conn_client_signalling_error",
    "sub_client_login_disabled",
    "deep_link_trying_to_open_demo_world_while_signed_in",
    "async_join_task_denied",
    "realms_timeline_required",
    "guest_withough_host",
    "failed_to_join_experience",
};
constexpr int kReasonNamesCount = (int)(sizeof(kReasonNames) / sizeof(kReasonNames[0]));

} // namespace

uint32_t Disconnect::ID() const
{
    return IDDisconnect;
}

std::string Disconnect::reasonName(int reason)
{
    if (reason >= 0 && reason < kReasonNamesCount) {
        return kReasonNames[reason];
    }
    // 网易/新版本可能使用协议表以外的编号，保留原值便于对照
    return "unknown(" + std::to_string(reason) + ")";
}

// 出站序列化：与 Deserializ **严格互逆**（同一个 packet_disconnect 容器定义）。
// 线格式（tools/minecraft-data_1.21.120_protocol.json 的 packet_disconnect）：
// ⚠ reason 必须 `WriteVarInt`（zigzag），不是 `WriteVarUInt`：
// ⚠ 包头 `WriteVarUInt32(ID())`：id=5 只需 1 字节，但工程约定统一用 VarUInt32
std::vector<unsigned char> Disconnect::Serializ()
{
    // 预留：包头 1 + reason 1 + bool 1 + 两个长度前缀(各 1) + 两份正文
    BinaryWriter bw(8 + message.size() + filteredMessage.size());
    bw.WriteVarUInt32(ID());
    bw.WriteVarInt(reason);              // zigzag32，与入站解码互逆
    bw.WriteBool(hideDisconnectReason);
    if (!hideDisconnectReason) {
        bw.WriteVarUInt((unsigned int)message.size());
        bw.Write(message.data(), message.size());
        bw.WriteVarUInt((unsigned int)filteredMessage.size());
        bw.Write(filteredMessage.data(), filteredMessage.size());
    }
    return bw.vect();
}

void Disconnect::Deserializ(const std::vector<unsigned char>& pack)
{
    // 先复位：解析中途失败时不应把上一包的残留值带给调用方
    reason = 0;
    hideDisconnectReason = false;
    message.clear();
    filteredMessage.clear();

    LOG(LOG_WARN, "[Disconnect] Deserializing disconnect packet, size: ", pack.size());
    if (pack.empty()) {
        LOG(LOG_WARN, "[Disconnect] empty packet, nothing to parse");
        return;
    }

    // 输出原始字节以便排查（畸形包/新协议字段变动时最直接的证据）
    {
        std::ostringstream hex_oss;
        hex_oss << "[Disconnect] Raw hex:";
        for (size_t i = 0; i < pack.size(); i++) {
            hex_oss << " " << std::hex << std::setfill('0') << std::setw(2) << (int)pack[i];
        }
        LOG(LOG_WARN, hex_oss.str());
    }

    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    // reason: DisconnectFailReason == zigzag32（varint 族，非定长 int16）
    reason = ZigZagDecode32((uint32_t)br.ReadVarInt());

    // hide_disconnect_reason: bool（协议 bool 即 1 字节）
    br.ReadBool(hideDisconnectReason);

    // hide_disconnect_reason 为 true 时协议规定没有后续字段
    if (!hideDisconnectReason) {
        message = br.ReadString();
        // filtered_message：少数服务端实现会省掉这个尾字段，
        // 读前先确认还有剩余字节，避免用「截断」去构造字符串
        if (br.m_pointer < pack.size()) {
            filteredMessage = br.ReadString();
        }
    }

    LOG(LOG_WARN, "[Disconnect] reason=", reason, " (", reasonName(reason),
        "), hideDisconnectReason=", (int)hideDisconnectReason,
        ", message=\"", message, "\"");
    if (!filteredMessage.empty()) {
        LOG(LOG_WARN, "[Disconnect] filteredMessage=\"", filteredMessage, "\"");
    }
}
