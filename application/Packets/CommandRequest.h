#pragma once
#include "PacketBase.h"
#include <string>
#include <utility>

// CommandOrigin.type：协议里是 varint 映射（player=0 ... executor=15）。
// 定长 char 只用于存储，写出时按 varint 编码。
enum class CommandOriginType : char {
    Player = 0x0,
    CommandBlock = 0x1,
    MinecartCommandBlock = 0x2,
    DevConsole = 0x3,
    Test = 0x4,
    AutomationPlayer = 0x5,
    ClientAutomation = 0x6,
    DedicatedServer = 0x7,
    Entity = 0x8,
    Virtual = 0x9,
    GameArgument = 0xA,
    EntityServer = 0xB,
    Precompiled = 0xC,
    GameDirectorEntityServer = 0xD,
    Scripting = 0xE,
    ExecuteContext = 0xF,
};

// 898（1.21.130）起 origin.type 从「varint 映射」改成**字符串**（名称不变）。
// 出站（CommandRequest）与入站（CommandOutput）都要用，放枚举旁一处维护。
inline const char* CommandOriginNameFromValue(unsigned int v) noexcept
{
    switch (v) {
        case 0:  return "player";
        case 1:  return "block";
        case 2:  return "minecart_block";
        case 3:  return "dev_console";
        case 4:  return "test";
        case 5:  return "automation_player";
        case 6:  return "client_automation";
        case 7:  return "dedicated_server";
        case 8:  return "entity";
        case 9:  return "virtual";
        case 10: return "game_argument";
        case 11: return "entity_server";
        case 12: return "precompiled";
        case 13: return "game_director_entity_server";
        case 14: return "script";
        case 15: return "executor";
        default: return "player";
    }
}

inline unsigned int CommandOriginValueFromName(const std::string& name) noexcept
{
    if (name.empty() || name == "player") return 0;
    if (name == "block")                    return 1;
    if (name == "minecart_block")           return 2;
    if (name == "dev_console")              return 3;
    if (name == "test")                     return 4;
    if (name == "automation_player")        return 5;
    if (name == "client_automation")        return 6;
    if (name == "dedicated_server")         return 7;
    if (name == "entity")                   return 8;
    if (name == "virtual")                  return 9;
    if (name == "game_argument")            return 10;
    if (name == "entity_server")            return 11;
    if (name == "precompiled")              return 12;
    if (name == "game_director_entity_server") return 13;
    if (name == "script")                   return 14;
    if (name == "executor")                 return 15;
    return 0;   // 未知名称：按 player 处理（服务端只会发映射表里的名字）
}

inline const char* CommandOriginName(::CommandOriginType t) noexcept
{
    return CommandOriginNameFromValue(static_cast<unsigned int>(t));
}

class CommandRequest :
    public PacketBase
{
public:
	uint32_t ID() const override;
	std::vector<unsigned char> Serializ() override;

    // 兼容我方调用点：NeoLib / Python/engine / py_prism_game 直接对这两个成员赋值
    // （req.command = ...; req.RandomUUID = ...），故必须是可读写的公开成员，
    // 而不是仅供访问器包裹的私有字段。Set/Get 系列即作用在它们上面。
    std::string command;
    std::string RandomUUID;

    void SetCommand(std::string value) { command = std::move(value); }
    const std::string& GetCommand() const noexcept { return command; }

    void SetCommandOrigin(::CommandOriginType value) noexcept { m_commandOrigin = value; }
    ::CommandOriginType GetCommandOrigin() const noexcept { return m_commandOrigin; }

    void SetRandomUUID(std::string value) { RandomUUID = std::move(value); }
    const std::string& GetRandomUUID() const noexcept { return RandomUUID; }

    void SetRequestID(std::string value) { m_requestID = std::move(value); }
    const std::string& GetRequestID() const noexcept { return m_requestID; }

    void SetPlayerID(int64_t value) noexcept { m_playerID = value; }
    int64_t GetPlayerID() const noexcept { return m_playerID; }

    void SetInternalSource(bool value) noexcept { m_internalSource = value; }
    bool GetInternalSource() const noexcept { return m_internalSource; }

    void SetCommandVersion(int value) noexcept { m_commandVersion = value; }
    int GetCommandVersion() const noexcept { return m_commandVersion; }

    void SetUnlimit(bool value) noexcept { m_unlimit = value; }
    bool GetUnlimit() const noexcept { return m_unlimit; }

private:
    ::CommandOriginType m_commandOrigin = ::CommandOriginType::Player;
    std::string m_requestID;
    int64_t m_playerID = -1;
    bool m_internalSource = false;
    // version：网易变体按 **zigzag32** 写出（见 .cpp 顶部判据），默认值沿用
    // NTvector 的 5111808 —— 该值在网易服上是可用的，不要随意改成协议版本号。
    int m_commandVersion = 5111808;
    // 缺它 ⇒ 服务端读 CommandRequest 时少一个字节 ⇒ 立即 reason=90 bad_packet。
    // 判据与现场日志见 CommandRequest.cpp。默认 false，与 NTvector 一致。
    bool m_unlimit = false;
};
