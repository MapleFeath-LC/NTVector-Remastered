#include "Network/TanHostSessionCodec.h"

#include "Core/Logger.h"
#include "Crypto/AES_GCM.h"
#include "Crypto/Base64Cpp.h"
#include "Crypto/BinaryWriter.h"
#include "Crypto/ECC.h"
#include "Crypto/ECDSA.h"
#include "Crypto/EasyUtils.h"
#include "Crypto/Sha256Utils.h"
#include "Network/TanHostConfig.h"
#include "Network/TanHostGuest.h"
#include "Network/TanHostUtil.h"

#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <json/json.h>

#include <sstream>
#include <string>
#include <vector>

namespace tanhost {

// Login 包体（id 之后）：
//   u32 BE 协议号 + varuint 总长 + u32 LE chainLen + chain + u32 LE skinLen + skin
// skin 是 clientData JWT（payload = base64url(base64(JSON))，JSON 里含 DeviceOS 等）。
bool ParseLoginChain(const std::vector<uint8_t>& msg, size_t begin, size_t end,
                     std::string* chain_json, std::string* skin_jwt) {
    if (skin_jwt) skin_jwt->clear();
    if (begin + 4 > end) return false;
    size_t p = begin + 4;                       // 跳过协议号
    uint32_t total = 0;
    if (!ReadVarUInt(msg, p, &total)) return false;
    if (total < 8 || p + 4 > end) return false;
    const uint8_t* q = msg.data() + p;
    const uint32_t chain_len = (uint32_t)q[0] | ((uint32_t)q[1] << 8) |
                               ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
    p += 4;
    // 总长 = chainLen + skinLen + 两个 4 字节长度字段，因此 chainLen 至多 total-8。
    if (chain_len == 0 || chain_len > total - 8 || p + chain_len > end) return false;
    chain_json->assign(msg.begin() + p, msg.begin() + p + chain_len);
    if (!skin_jwt) return true;

    const size_t after_chain = p + chain_len;
    if (after_chain + 4 > end) return false;
    const uint8_t* r = msg.data() + after_chain;
    const uint32_t skin_len = (uint32_t)r[0] | ((uint32_t)r[1] << 8) |
                              ((uint32_t)r[2] << 16) | ((uint32_t)r[3] << 24);
    const size_t skin_begin = after_chain + 4;
    // skinLen 必须仍落在 total 之内，且不能越出实际消息范围。
    if (skin_len > total - 8 - chain_len || skin_begin + skin_len > end) return false;
    skin_jwt->assign(msg.begin() + skin_begin, msg.begin() + skin_begin + skin_len);
    return true;
}

// 从登录链里取客户端公钥：{Certificate:"{chain:[...]}"} 或直接 {chain:[...]}，
// 首个带 x5u 的 JWT header 即客户端 ECDH 公钥（与 BDS 的取值口径一致）。
std::string ExtractClientPublicKey(const std::string& chain_json) {
    Json::Value root;
    if (!ParseJsonText(chain_json, &root)) return std::string();

    Json::Value chain_root = root;
    if (root["Certificate"].isString()) {
        Json::Value inner;
        if (!ParseJsonText(root["Certificate"].asString(), &inner)) return std::string();
        chain_root = inner;
    }
    const Json::Value& chain = chain_root["chain"];
    if (!chain.isArray()) return std::string();

    for (Json::ArrayIndex i = 0; i < chain.size(); ++i) {
        if (!chain[i].isString()) continue;
        std::string header_b64, payload_b64, sig_b64;
        if (!Easy::split_jwt(chain[i].asString(), header_b64, payload_b64, sig_b64)) continue;
        const std::string header =
            Base64Cpp::base64_decode(Easy::base64url_decode_s(header_b64));
        Json::Value header_json;
        if (!ParseJsonText(header, &header_json)) continue;
        const std::string x5u = header_json["x5u"].asString();
        if (!x5u.empty()) return x5u;
    }
    return std::string();
}

// 从登录链里取玩家显示名：首个 JWT payload 的 extraData.displayName。
// 桥接模式用它作为目标服务器上的玩家名（客人身份无法直接复用私钥）。
std::string ExtractClientDisplayName(const std::string& chain_json) {
    Json::Value root;
    if (!ParseJsonText(chain_json, &root)) return std::string();

    Json::Value chain_root = root;
    if (root["Certificate"].isString()) {
        Json::Value inner;
        if (!ParseJsonText(root["Certificate"].asString(), &inner)) return std::string();
        chain_root = inner;
    }
    const Json::Value& chain = chain_root["chain"];
    if (!chain.isArray()) return std::string();

    for (Json::ArrayIndex i = 0; i < chain.size(); ++i) {
        if (!chain[i].isString()) continue;
        std::string header_b64, payload_b64, sig_b64;
        if (!Easy::split_jwt(chain[i].asString(), header_b64, payload_b64, sig_b64)) continue;
        const std::string payload =
            Base64Cpp::base64_decode(Easy::base64url_decode_s(payload_b64));
        Json::Value payload_json;
        if (!ParseJsonText(payload, &payload_json)) continue;
        const std::string name = payload_json["extraData"]["displayName"].asString();
        if (!name.empty()) return name;
    }
    return std::string();
}

// 从 Login 的 clientData/skin JWT 取原始 JSON：
//   JWT payload = base64url(base64(JSON))，JSON 里含 DeviceOS/DeviceModel/语言等；
//   Geyser 用这些字段决定玩家显示的“客户端平台”。本地 JSON 无法解析时返回空，调用方回退。
std::string ExtractSkinDataJson(const std::string& skin_jwt) {
    if (skin_jwt.empty()) return std::string();
    std::string header_b64, payload_b64, sig_b64;
    if (!Easy::split_jwt(skin_jwt, header_b64, payload_b64, sig_b64)) return std::string();
    const std::string json =
        Base64Cpp::base64_decode(Easy::base64url_decode_s(payload_b64));
    Json::Value root;
    if (!ParseJsonText(json, &root) || !root.isObject()) return std::string();
    return json;
}

// 生成房主 P-384 密钥对、salt，并与客户端公钥完成 ECDH，建好收发密码上下文。
bool PrepareHandshakeKeys(HostGuest* st, const std::string& client_pub_b64,
                          std::string* err) {
    std::string pub_pem;
    std::string priv_pem;
    EVP_PKEY* own_key = ECC::GetECPair(&pub_pem, &priv_pem);
    if (!own_key) {
        *err = "生成房主 EC 密钥对失败";
        return false;
    }

    // x5u = 标准 base64(SubjectPublicKeyInfo DER)
    unsigned char* der = nullptr;
    const int der_len = i2d_PUBKEY(own_key, &der);
    if (der_len <= 0 || !der) {
        *err = "导出房主公钥 DER 失败";
        EVP_PKEY_free(own_key);
        return false;
    }
    st->server_pub_b64 = Base64Cpp::base64_encode(der, (size_t)der_len);
    OPENSSL_free(der);

    // salt：16 字节随机数
    st->salt.assign(16, 0);
    if (RAND_bytes(st->salt.data(), (int)st->salt.size()) != 1) {
        *err = "生成握手 salt 失败";
        EVP_PKEY_free(own_key);
        return false;
    }
    // 与真实网易服务端抓包一致：标准 base64、**保留**尾部填充（"AA=="），
    // 16 字节 → 24 字符。客户端按标准 base64 解码，不能想当然地去填充。
    st->salt_b64 = Base64Cpp::base64_encode(st->salt.data(), st->salt.size());

    // 客户端公钥来自不可信输入：用非致命的加载/协商接口，失败只丢本次握手。
    EC_KEY* client_ec = ECC::load_ec_public_key_from_pem(Easy::convertToPEM(client_pub_b64));
    EVP_PKEY* client_key = ECC::wrap_ec_public_key_safe(client_ec);
    if (!client_key) {
        *err = "客户端公钥解析失败";
        EVP_PKEY_free(own_key);
        return false;
    }
    std::vector<unsigned char> secret;
    const bool derived = ECC::derive_shared_secret_safe(own_key, client_key, secret);
    EVP_PKEY_free(client_key);
    if (!derived) {
        *err = "ECDH 共享密钥协商失败";
        EVP_PKEY_free(own_key);
        return false;
    }
    if (st->salt.size() + secret.size() != 0x40) {
        *err = "salt + 共享密钥长度不是 64 字节";
        EVP_PKEY_free(own_key);
        return false;
    }

    std::string combo(st->salt.begin(), st->salt.end());
    combo.append(secret.begin(), secret.end());
    unsigned char hash[32];
    if (!calculate_sha256(combo.data(), (int)combo.size(), hash)) {
        *err = "会话密钥 SHA256 派生失败";
        EVP_PKEY_free(own_key);
        return false;
    }
    st->session_key.assign(hash, hash + 32);

    // CTR 初始计数器块 = 会话密钥前 12 字节 + 00 00 00 02（与客户端 AESInitialize 一致）。
    std::vector<unsigned char> iv(st->session_key.begin(), st->session_key.begin() + 12);
    iv.push_back(0x00);
    iv.push_back(0x00);
    iv.push_back(0x00);
    iv.push_back(0x02);
    st->send_cipher = std::make_unique<AesGcm>(st->session_key, iv, false);
    st->recv_cipher = std::make_unique<AesGcm>(st->session_key, iv, true);
    if (!st->send_cipher->valid() || !st->recv_cipher->valid()) {
        st->send_cipher.reset();
        st->recv_cipher.reset();
        *err = "AES-GCM 上下文初始化失败";
        EVP_PKEY_free(own_key);
        return false;
    }

    st->server_key = own_key;
    return true;
}

// 自检：按客户端的校验口径，用 JWT 自带的 x5u 公钥验证 ES384 签名。
// JWS 的 ES384 签名是 R‖S 各 48 字节（不是 DER），需先转回 DER 再交给 OpenSSL。
bool VerifyHandshakeJwt(const std::string& jwt, const std::string& x5u_b64) {
    std::string header_b64, payload_b64, sig_b64;
    if (!Easy::split_jwt(jwt, header_b64, payload_b64, sig_b64)) return false;
    const std::string signing_input = header_b64 + "." + payload_b64;

    const std::string sig_raw = Base64Cpp::base64_decode(Easy::base64url_decode_s(sig_b64));
    if (sig_raw.size() != 96) return false;

    ECDSA_SIG* sig = ECDSA_SIG_new();
    if (!sig) return false;
    BIGNUM* r = BN_bin2bn(reinterpret_cast<const unsigned char*>(sig_raw.data()), 48, nullptr);
    BIGNUM* s = BN_bin2bn(reinterpret_cast<const unsigned char*>(sig_raw.data()) + 48, 48, nullptr);
    if (!r || !s || ECDSA_SIG_set0(sig, r, s) != 1) {
        BN_free(r);
        BN_free(s);
        ECDSA_SIG_free(sig);
        return false;
    }
    unsigned char* der = nullptr;
    const int der_len = i2d_ECDSA_SIG(sig, &der);
    ECDSA_SIG_free(sig);
    if (der_len <= 0 || !der) return false;

    EC_KEY* ec = ECC::load_ec_public_key_from_pem(Easy::convertToPEM(x5u_b64));
    EVP_PKEY* pub = ECC::wrap_ec_public_key_safe(ec);
    if (!pub) {
        OPENSSL_free(der);
        return false;
    }
    EVP_MD_CTX* md = EVP_MD_CTX_new();
    bool ok = false;
    if (md && EVP_DigestVerifyInit(md, nullptr, EVP_sha384(), nullptr, pub) == 1) {
        ok = EVP_DigestVerify(md, der, (size_t)der_len,
                              reinterpret_cast<const unsigned char*>(signing_input.data()),
                              signing_input.size()) == 1;
    }
    EVP_MD_CTX_free(md);
    EVP_PKEY_free(pub);
    OPENSSL_free(der);
    return ok;
}

// 构造握手 JWT（签名覆盖 base64url(header) + "." + base64url(payload)）。
std::string BuildHandshakeJwt(const HostGuest& st) {
    Json::Value header;
    header["alg"] = "ES384";
    header["x5u"] = st.server_pub_b64;
    Json::Value payload;
    payload["salt"] = st.salt_b64;

    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    // 真实服务端的 header / payload JSON 末尾都带一个换行（抓包解码可见），
    // 这里保持一致（对 JSON 解析无影响，但能让字节形态与真实包对齐）。
    const std::string header_str = Json::writeString(builder, header) + "\n";
    const std::string payload_str = Json::writeString(builder, payload) + "\n";
    const std::string encoded_header =
        Easy::base64url_encode_s(Base64Cpp::base64_encode(header_str));
    const std::string encoded_payload =
        Easy::base64url_encode_s(Base64Cpp::base64_encode(payload_str));
    const std::string signing_input = encoded_header + "." + encoded_payload;

    std::string signature;
    try {
        signature = ECDSA::sign_es384(signing_input, EVP_PKEY_get0_EC_KEY(st.server_key));
    }
    catch (const std::exception& e) {
        LOG(LOG_ERROR, "[TanHost] ES384 签名失败：", e.what());
        return std::string();
    }
    const std::string jwt = signing_input + "." +
        Easy::base64url_encode_s(Base64Cpp::base64_encode(signature));
    LOG(LOG_VERBOSE, "[TanHost] handshake JWT len=", jwt.size(),
        " parts=", encoded_header.size(), "+", encoded_payload.size(), "+",
        Easy::base64url_encode_s(Base64Cpp::base64_encode(signature)).size(),
        " sig_self_check=", VerifyHandshakeJwt(jwt, st.server_pub_b64) ? "ok" : "FAILED");
    return jwt;
}

//  StartGame 运行时构造（1.21.130 / protocol 898）
// 不再回放抓包 blob：字段顺序与类型来自 minecraft-data（1.21.120 StartGame）+ 实抓
// 包核对（1082/1087 字节两个样本结构一致）。1.21.130 比 1.21.120 多出 85 字节尾部
// （43 字节 0 + 36 字符 UUID 字符串 + 4 个 true + 1 个 false），按实抓值常量输出。
// 值本身取自实抓样本（客户端已验证可接受），后续要换世界/名次只改对应参数即可。
// 编码统一走 Crypto/BinaryWriter（varint/zigzag/小端标量/协议字符串的唯一实现），
// 不再在本文件里维护一套重复的字节缓冲。
// StartGame 的 Engine 字段是三段版本（如 1.21.130）；建房参数里是四段（1.21.130.0）。
std::string EngineVersion(const std::string& game_version) {
    std::vector<std::string> parts;
    std::stringstream ss(game_version);
    std::string p;
    while (std::getline(ss, p, '.')) parts.push_back(p);
    while (parts.size() > 3) parts.pop_back();
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += '.';
        out += parts[i];
    }
    return out.empty() ? game_version : out;
}

std::vector<uint8_t> BuildStartGamePacket(const HostConfig& cfg) {
    struct Rule { const char* name; uint8_t type; bool bval; uint32_t ival; };
    // type: 1=bool, 2=int（与实抓包一致；全部 editable=true）
    static const Rule kRules[] = {
        { "commandBlockOutput",        1, false, 0 },
        { "doDayLightCycle",           1, false,  0 },
        { "doEntityDrops",             1, false,  0 },
        { "doFireTick",                1, false,  0 },
        { "recipesUnlock",             1, true,  0 },
        { "doLimitedCrafting",         1, false, 0 },
        { "doMobLoot",                 1, false,  0 },
        { "doMobSpawning",             1, false,  0 },
        { "doTileDrops",               1, false,  0 },
        { "doWeatherCycle",            1, false,  0 },
        { "drowningDamage",            1, false,  0 },
        { "fallDamage",                1, false,  0 },
        { "fireDamage",                1, false,  0 },
        { "keepInventory",             1, true,  0 },
        { "mobGriefing",               1, false,  0 },
        { "pvp",                       1, false,  0 },
        { "showCoordinates",           1, true,  0 },
        { "locatorBar",                1, true,  0 },
        { "showDaysPlayed",            1, true, 0 },
        { "naturalRegeneration",       1, true,  0 },
        { "tntExplodes",               1, false,  0 },
        { "sendCommandFeedback",       1, true,  0 },
        { "maxCommandChainLength",     2, false, 131070 },
        { "doInsomnia",                1, false,  0 },
        { "commandBlocksEnabled",      1, true,  0 },
        { "randomTickSpeed",           2, false, 1 },
        { "doImmediateRespawn",        1, false, 0 },
        { "showDeathMessages",         1, true,  0 },
        { "functionCommandLimit",      2, false, 20000 },
        { "spawnRadius",               2, false, 0 },
        { "showTags",                  1, true,  0 },
        { "freezeDamage",              1, true,  0 },
        { "respawnBlocksExplode",      1, false,  0 },
        { "showBorderEffect",          1, true,  0 },
        { "showRecipeMessages",        1, true,  0 },
        { "playersSleepingPercentage", 2, false, 200 },
        { "projectilesCanBreakBlocks", 1, true,  0 },
        { "tntExplosionDropDecay",     1, false,  0 },
    };

    BinaryWriter b(1200);
    const std::string engine = EngineVersion(cfg.game_version);
    b.WriteVarInt64(-1983724034LL);  // EntityUniqueID
    b.WriteVarUInt64(1);              // EntityRuntimeID
    b.WriteVarInt32(5);               // PlayerGameMode (5=fallback→WorldGameMode)
    b.WriteFloat(0.0f); b.WriteFloat(2.0f); b.WriteFloat(0.0f);   // PlayerPosition
    b.WriteFloat(0.0f); b.WriteFloat(0.0f);         // Rotation
    b.WriteInt64(static_cast<long long>(1983724034ull));   // WorldSeed
    b.WriteInt16(0);                  // SpawnBiomeType
    b.WriteStringUTF("minecraft:plains");   // UserDefinedBiomeName
    b.WriteVarInt32(0);               // Dimension
    b.WriteVarInt32(2);               // Generator
    b.WriteVarInt32(1);               // WorldGameMode
    b.WriteBool(false);               // Hardcore
    b.WriteVarInt32(0);               // Difficulty
    b.WriteVarInt32(0); b.WriteVarUInt64(2); b.WriteVarInt32(0);    // WorldSpawn (x,y,z)
    b.WriteBool(true);                // AchievementsDisabled
    b.WriteVarInt32(0);               // EditorWorldType
    b.WriteBool(false);               // CreatedInEditor
    b.WriteBool(false);               // ExportedFromEditor
    b.WriteVarInt32(581403);          // DayCycleLockTime
    b.WriteVarInt32(0);               // EducationEditionOffer
    b.WriteBool(false);               // EducationFeaturesEnabled
    b.WriteStringUTF("");             // EducationProductID
    b.WriteFloat(0.0f); b.WriteFloat(0.0f);         // RainLevel / LightningLevel
    b.WriteBool(false);               // ConfirmedPlatformLockedContent
    b.WriteBool(true);                // MultiPlayerGame
    b.WriteBool(true);                // LANBroadcastEnabled
    b.WriteVarUInt64(6); b.WriteVarUInt64(6);       // XBL/PlatformBroadcastMode
    b.WriteBool(true);                // CommandsEnabled
    b.WriteBool(false);               // TexturePackRequired
    b.WriteVarUInt64(sizeof(kRules) / sizeof(kRules[0]));
    for (const Rule& r : kRules) {
        b.WriteStringUTF(r.name);
        b.WriteBool(true);            // editable
        b.WriteVarUInt64(r.type);
        if (r.type == 1) b.WriteBool(r.bval);
        else b.WriteVarUInt64(r.ival);
    }
    b.WriteInt32(0);                  // Experiments (li32 count)
    b.WriteBool(false);               // ExperimentsPreviouslyToggled
    b.WriteBool(false);               // BonusChestEnabled
    b.WriteBool(false);               // StartWithMapEnabled
    b.WriteUInt8(2);                  // PlayerPermissions (2=operator)
    b.WriteInt32(4);                  // ServerChunkTickRadius
    b.WriteBool(false);               // HasLockedBehaviourPack
    b.WriteBool(false);               // HasLockedTexturePack
    b.WriteBool(false);               // FromLockedWorldTemplate
    b.WriteBool(true);                // MSAGamerTagsOnly
    b.WriteBool(false);               // FromWorldTemplate
    b.WriteBool(false);               // WorldTemplateSettingsLocked
    b.WriteBool(false);               // OnlySpawnV1Villagers
    b.WriteBool(false);               // PersonaDisabled
    b.WriteBool(false);               // CustomSkinsDisabled
    b.WriteBool(false);               // EmoteChatMuted
    b.WriteStringUTF("*");            // BaseGameVersion
    b.WriteInt32(16);                 // LimitedWorldWidth
    b.WriteInt32(16);                 // LimitedWorldDepth
    b.WriteBool(false);               // IsNewNether
    b.WriteStringUTF(""); b.WriteStringUTF("");     // EducationSharedResourceURI
    b.WriteBool(false);               // ForceExperimentalGameplay
    b.WriteUInt8(0);                  // ChatRestrictionLevel
    b.WriteBool(false);               // DisablePlayerInteractions
    b.WriteStringUTF("");             // ServerIdentifier
    b.WriteStringUTF("");             // WorldIdentifier
    b.WriteStringUTF("");             // ScenarioIdentifier
    b.WriteStringUTF(std::to_string(cfg.user_unique_id));   // OwnerIdentifier（房主账号 ID）
    b.WriteStringUTF("MFLC_Transfer");        // LevelID（保持默认实抓值）
    b.WriteStringUTF("MFLC_Transfer");        // WorldName（保持默认实抓值）
    b.WriteStringUTF("00000000-0000-0000-0000-000000000000");  // PremiumWorldTemplateID
    b.WriteBool(false);               // IsTrial
    b.WriteVarInt32(40);              // RewindHistorySize
    b.WriteBool(true);                // ServerAuthoritativeBlockBreaking
    b.WriteInt64(1);                  // CurrentTick
    b.WriteVarInt32(0);               // EnchantmentSeed
    b.WriteVarUInt64(0);              // BlockProperties count（无自定义方块）
    b.WriteStringUTF("<raknet>bc2f-ca96-38a1-a25d");   // MultiplayerCorrelationID（实抓形态）
    b.WriteBool(true);                // ServerAuthoritativeInventory
    b.WriteStringUTF(engine);   // Engine（游戏版本，随建房版本同步）
    // PropertyData：网络小端 NBT 空 compound（tag=0x0A、varint 名长=0、TAG_End=0）
    b.WriteUInt8(0x0A); b.WriteUInt8(0x00); b.WriteUInt8(0x00);
    b.WriteInt64(static_cast<long long>(8613921782034952844ull));    // BlockPaletteChecksum
    for (int i = 0; i < 16; ++i) b.WriteUInt8(0);   // WorldTemplateID（空 UUID）
    b.WriteBool(false);               // ClientSideGeneration
    b.WriteBool(true);                // BlockNetworkIDsAreHashes
    b.WriteBool(true);                // TickDeathSystems
    b.WriteBool(false);               // ServerControlledSound
    // 1.21.130 相比 1.21.120 多出的 85 字节尾部（实抓常量）；1.21.120 客户端不含这段。
    if (engine != "1.21.120") {
        for (int i = 0; i < 43; ++i) b.WriteUInt8(0);
        b.WriteStringUTF("00000000-0000-0000-0000-000000000000");
        b.WriteBool(true); b.WriteBool(true); b.WriteBool(true); b.WriteBool(true); b.WriteBool(false);
    }
    return b.vect();
}

// ResourcePacksInfo（id=6）：本房间不提供资源包，也不使用世界模板。
// 按实抓 28 字节解出的字段序：
//   must_accept / has_addons / has_scripts / disable_vibrant_visuals（4 个 bool）
//   world_template_uuid（16 字节裸 UUID，空）
//   world_template_version（String）
//   behaviour_pack_count / texture_pack_count（两个 varuint 计数，均为 0）
std::vector<uint8_t> BuildResourcePacksInfoPacket() {
    BinaryWriter b(32);
    b.WriteBool(false);               // must_accept
    b.WriteBool(false);               // has_addons
    b.WriteBool(false);               // has_scripts
    b.WriteBool(false);               // disable_vibrant_visuals
    for (int i = 0; i < 16; ++i) b.WriteUInt8(0);   // world_template_uuid（空 UUID）
    b.WriteStringUTF("0.0.0");        // world_template_version
    b.WriteVarUInt64(0);              // behaviour_pack_count
    b.WriteVarUInt64(0);              // texture_pack_count
    return b.vect();
}

// ResourcePackStack（id=7）：资源包栈为空，客户端收到后直接进入 StartGame。
// 与实抓 12 字节逐字节一致：must_accept(0) + 资源包计数(0) + base_game_version("*")
// + experiments_previously_toggled(0) + 协议 898 尾部 7 字节（实抓全 0）。
std::vector<uint8_t> BuildResourcePackStackPacket() {
    BinaryWriter b(16);
    b.WriteBool(false);               // must_accept
    b.WriteVarUInt64(0);              // 资源包计数（空）
    b.WriteStringUTF("*");            // base_game_version
    b.WriteBool(false);               // experiments_previously_toggled
    for (int i = 0; i < 7; ++i) b.WriteUInt8(0);   // 协议 898 尾部字段（实抓全 0）
    return b.vect();
}

} // namespace tanhost
