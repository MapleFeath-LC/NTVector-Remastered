#pragma once
#include "PacketBase.h"
#include <string>
#include <vector>

// Text 线格式诊断落盘：把收发原文 / 判定出的 schema / 断线原因追加到
// 进程当前目录的 text_wire.log（每次进程启动重建）。线上排障时整份回传即可。
void TextWireTrace(const std::string& line);

// 同一份 trace 用的 hex 格式（实现见 Text.cpp）；CommandRequest/CommandOutput 也用它，
// 保证 text_wire.log 里的字节串风格一致、可直接逐字节比对。
std::string TextWireHex(const std::vector<unsigned char>& data, size_t maxBytes);

// 出站 Text 布局的失败回退（A4）。Disconnect 到达时由 CallbackManager 调用。
// reason == 90(bad_packet) 且本会话刚发过出站 Text 时，把出站布局切到另一套并记 WARN；
// 下一次发送即用新布局（等价于「失败后自动切换重试一次」）。
// 返回 true 表示发生了切换。切到新布局后若收到可信的入站 Text，回退会被自动清除。
bool TextNotifyDisconnectReason(unsigned char reason);

// TextPacket(9) 的线格式在服务端有 11 种 msg_type，每种字段布局不同。
// 本类的字段集合 = 既有消费面（type/_data/_data2/SysMsg/PlayerID）**加** VQ 兼容层
// 所需的全字段（source_name/message/parameters/xuid/platform_chat_id/filtered_message），
// 一次解析同时产出两套，避免同一条流走两遍。
class Text :
    public PacketBase
{
public:
	uint32_t ID() const override;
	void Deserializ(const std::vector<unsigned char>& pack) override;
	std::vector<unsigned char> Serializ() override;

	// ---- 既有消费字段（保持语义不变：on_text 3 参 / NeoPushChatTyped 依赖它们）----
	uint8_t type = 0;
	std::string _data;      // = source_name（chat/whisper/announcement）；其余类型为空
	std::string _data2;     // = message
	std::string SysMsg;     // = filtered_message
	std::string PlayerID;   // = platform_chat_id

	// ---- VQ 兼容层新增字段（对齐部署侧 proton.py::_on_text_packet 的 event_data）----
	bool needs_translation = false;
	std::string source_name;                 // 发送者名（仅 1/7/8 有）
	std::string message;                     // 正文 / 翻译键
	std::vector<std::string> parameters;     // 仅 2/3/4/10（translation/popup/jukebox/command）
	std::string xuid;
	std::string platform_chat_id;
	std::string filtered_message;

	// ---- 网易扩展（NetEase 定制，FFM/PhoenixBuilder 血统的线格式）----
	// chat(1) 在 xuid/platform_chat_id/filtered_message 之后**还**跟一个字符串数组，
	// 实测内容为 {"PlayerId", "<本机实体 runtime id>"}；popup(3) 之后还跟一个字符串。
	// 服务端按类型无条件读这两段，缺了就是读越界 —— 临床表现为 reason=90 bad_packet。
	std::vector<std::string> netease_extra;   // chat(1) 尾部的字符串数组
	std::string netease_extra_popup;          // popup(3) 尾部的字符串

	// ---- 898(1.21.130) 的新版 TextPacket 头部 ----
	// 1.21.130 把 Text 重排成：
	//   needs_translation(bool) -> category(u8) -> 容器串(3/6 个) -> type(u8) -> ...
	// category: 0=message_only(6 串) / 1=authored(3 串) / 2=parameters(3 串)。
	// 这里存解析结果：category 用于回退取正文，category_texts 是容器原样内容，
	// has_filtered_message 对应「bool + 可选 filtered_message」那一段。
	uint8_t category = 0;                       // 0 = 出站时按 type 自动推导
	std::vector<std::string> category_texts;    // 解析到的容器内容（槽位与 type 对应）
	bool has_filtered_message = false;
};
