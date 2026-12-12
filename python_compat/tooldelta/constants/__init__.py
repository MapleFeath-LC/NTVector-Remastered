# -*- coding: utf-8 -*-
"""事件类型与常量（对齐 ToolDelta ``tooldelta.constants``）。"""
import os
import pathlib
import sys
if sys.version_info[0] < 3:
    string_types = (str, unicode)
else:
    string_types = (str,)

# 插件根目录：与 PythonRuntime 同步的 VECTOR_PLUGIN_DIR 一致
TOOLDELTA_CLASSIC_PLUGIN_PATH = pathlib.Path(os.path.abspath(
    os.environ.get("VECTOR_PLUGIN_DIR") or "./scripts"))
TOOLDELTA_PLUGIN_STORE_PATH = pathlib.Path(os.path.abspath("./plugin_data"))
TOOLDELTA_PLUGIN_DATA_DIR = TOOLDELTA_PLUGIN_STORE_PATH
TOOLDELTA_PLUGIN_CFG_DIR = pathlib.Path(os.path.abspath("./plugin_configs"))
TOOLDELTA_PLUGIN_CACHE_DIR = pathlib.Path(os.path.abspath("./plugin_data/cache"))
PLUGIN_TYPE_MAPPING = {"classic": "classic"}


# ---------------------------------------------------------------------------
# Event types (manual replacements for @dataclass)
# ---------------------------------------------------------------------------

class BasicEvent(object):
    pass


class FrameExit(BasicEvent):
    def __init__(self, signal=0, reason=""):
        self.signal = signal
        self.reason = reason


class InternalBroadcast(BasicEvent):
    def __init__(self, evt_name="", data=None):
        self.evt_name = evt_name
        self.data = data


class ChatEvent(BasicEvent):
    def __init__(self, player="", msg=""):
        self.player = player
        self.msg = msg


class DeathEvent(BasicEvent):
    def __init__(self, player="", death_type=""):
        self.player = player
        self.death_type = death_type


class AttackEvent(BasicEvent):
    def __init__(self, origin_player="", target_player="", weapon_name=""):
        self.origin_player = origin_player
        self.target_player = target_player
        self.weapon_name = weapon_name


# ---------------------------------------------------------------------------
# Constants (IntEnum-compatible)
# ---------------------------------------------------------------------------

class _IntEnumMixin(object):
    """Minimal IntEnum-like mixin for Python 2."""
    pass


class SysStatus(_IntEnumMixin, int):
    NORMAL_EXIT = 0
    ERROR_EXIT = 1
    RESTART = 2
    UPDATE_REQUIRED = 3
    NETWORK_ERROR = 4
    AUTH_FAILED = 5


class TextType(_IntEnumMixin, int):
    TextTypeRaw = 0
    TextTypeChat = 1
    TextTypeTranslation = 2
    TextTypePopup = 3
    TextTypeTip = 5
    TextTypeSystem = 6
    TextTypeWhisper = 7
    TextTypeAnnouncement = 8
    # 9/10/11 是 1.21.x 的 JSON 文本类型（object_whisper / object / object_announcement）。
    # 旧表只到 8，导致 packet_transition 里的 `TextType.TextTypeObjectWhisper`
    # 在运行到该 case 时抛 AttributeError（整条文本解析中断）。
    TextTypeObjectWhisper = 9
    TextTypeObject = 10
    TextTypeObjectAnnouncement = 11


class PacketIDS(_IntEnumMixin, int):
    # ------------------------------------------------------------------
    # 本表由 tools/gen_packetids.py 生成，来源：
    #   application/Packets/PacketBase.h（与 1.21.120 协议 JSON 一致率 99%）
    #   + tools/minecraft-data_1.21.120_protocol.json 的 mcpe_packet 映射
    # 旧表（489 条、一致率仅 17%）已存档于 docs/PacketIDS_旧表存档.md。
    # ⚠ 不要手工编辑；改 ID 请改 PacketBase.h 后重跑生成脚本。
    # ------------------------------------------------------------------
    IDLogin = 1
    IDPlayStatus = 2
    IDServerToClientHandshake = 3
    IDClientToServerHandshake = 4
    IDDisconnect = 5
    IDResourcePacksInfo = 6
    IDResourcePackStack = 7
    IDResourcePackClientResponse = 8
    IDText = 9
    IDSetTime = 10
    IDStartGame = 11
    IDAddPlayer = 12
    IDAddActor = 13
    IDRemoveActor = 14
    IDAddItemActor = 15
    IDAddItemEntity = 15
    IDServerPostMove = 16
    IDTakeItemActor = 17
    IDTakeItemEntity = 17
    IDMoveActorAbsolute = 18
    IDMoveEntity = 18
    IDMovePlayer = 19
    IDPassengerJump = 20
    IDRiderJump = 20
    IDUpdateBlock = 21
    IDAddPainting = 22
    IDTickSync = 23
    IDLevelSoundEventOld = 24
    IDLevelSoundEventV1 = 24
    IDLevelEvent = 25
    IDBlockEvent = 26
    IDActorEvent = 27
    IDEntityEvent = 27
    IDMobEffect = 28
    IDUpdateAttributes = 29
    IDInventoryTransaction = 30
    IDMobEquipment = 31
    IDMobArmorEquipment = 32
    IDMobArmourEquipment = 32
    IDInteract = 33
    IDBlockPickRequest = 34
    IDActorPickRequest = 35
    IDEntityPickRequest = 35
    IDPlayerAction = 36
    IDHurtArmor = 38
    IDHurtArmour = 38
    IDSetActorData = 39
    IDSetEntityData = 39
    IDSetActorMotion = 40
    IDSetEntityMotion = 40
    IDSetActorLink = 41
    IDSetEntityLink = 41
    IDSetHealth = 42
    IDSetSpawnPosition = 43
    IDAnimate = 44
    IDRespawn = 45
    IDContainerOpen = 46
    IDContainerClose = 47
    IDPlayerHotBar = 48
    IDPlayerHotbar = 48
    IDInventoryContent = 49
    IDInventorySlot = 50
    IDContainerSetData = 51
    IDCraftingData = 52
    IDCraftingEvent = 53
    IDGUIDataPickItem = 54
    IDGuiDataPickItem = 54
    IDAdventureSettings = 55
    IDBlockActorData = 56
    IDBlockEntityData = 56
    IDPlayerInput = 57
    IDLevelChunk = 58
    IDSetCommandsEnabled = 59
    IDSetDifficulty = 60
    IDChangeDimension = 61
    IDSetPlayerGameType = 62
    IDPlayerList = 63
    IDSimpleEvent = 64
    IDEvent = 65
    IDSpawnExperienceOrb = 66
    IDClientBoundMapItemData = 67
    IDClientboundMapItemData = 67
    IDMapInfoRequest = 68
    IDRequestChunkRadius = 69
    IDChunkRadiusUpdate = 70
    IDChunkRadiusUpdated = 70
    IDItemFrameDropItem = 71
    IDGameRulesChanged = 72
    IDCamera = 73
    IDBossEvent = 74
    IDShowCredits = 75
    IDAvailableCommands = 76
    IDCommandRequest = 77
    IDCommandBlockUpdate = 78
    IDCommandOutput = 79
    IDUpdateTrade = 80
    IDUpdateEquip = 81
    IDUpdateEquipment = 81
    IDResourcePackDataInfo = 82
    IDResourcePackChunkData = 83
    IDResourcePackChunkRequest = 84
    IDTransfer = 85
    IDPlaySound = 86
    IDStopSound = 87
    IDSetTitle = 88
    IDAddBehaviorTree = 89
    IDAddBehaviourTree = 89
    IDStructureBlockUpdate = 90
    IDShowStoreOffer = 91
    IDPurchaseReceipt = 92
    IDPlayerSkin = 93
    IDSubClientLogin = 94
    IDAutomationClientConnect = 95
    IDInitiateWebSocketConnection = 95
    IDSetLastHurtBy = 96
    IDBookEdit = 97
    IDNPCRequest = 98
    IDNpcRequest = 98
    IDPhotoTransfer = 99
    IDModalFormRequest = 100
    IDModalFormResponse = 101
    IDServerSettingsRequest = 102
    IDServerSettingsResponse = 103
    IDShowProfile = 104
    IDSetDefaultGameType = 105
    IDRemoveObjective = 106
    IDSetDisplayObjective = 107
    IDSetScore = 108
    IDLabTable = 109
    IDUpdateBlockSynced = 110
    IDMoveActorDelta = 111
    IDMoveEntityDelta = 111
    IDSetScoreboardIdentity = 112
    IDSetLocalPlayerAsInitialised = 113
    IDSetLocalPlayerAsInitialized = 113
    IDUpdateSoftEnum = 114
    IDNetworkStackLatency = 115
    IDScriptCustomEvent = 117
    IDSpawnParticleEffect = 118
    IDAvailableActorIdentifiers = 119
    IDAvailableEntityIdentifiers = 119
    IDLevelSoundEventV2 = 120
    IDNetworkChunkPublisherUpdate = 121
    IDBiomeDefinitionList = 122
    IDLevelSoundEvent = 123
    IDLevelEventGeneric = 124
    IDLecternUpdate = 125
    IDVideoStreamConnect = 126
    IDAddEntity = 127
    IDRemoveEntity = 128
    IDClientCacheStatus = 129
    IDOnScreenTextureAnimation = 130
    IDMapCreateLockedCopy = 131
    IDStructureTemplateDataExportRequest = 132
    IDStructureTemplateDataRequest = 132
    IDStructureTemplateDataExportResponse = 133
    IDStructureTemplateDataResponse = 133
    IDUpdateBlockProperties = 134
    IDClientCacheBlobStatus = 135
    IDClientCacheMissResponse = 136
    IDEducationSettings = 137
    IDEmote = 138
    IDMultiPlayerSettings = 139
    IDMultiplayerSettings = 139
    IDSettingsCommand = 140
    IDAnvilDamage = 141
    IDCompletedUsingItem = 142
    IDNetworkSettings = 143
    IDPlayerAuthInput = 144
    IDCreativeContent = 145
    IDPlayerEnchantOptions = 146
    IDItemStackRequest = 147
    IDItemStackResponse = 148
    IDPlayerArmorDamage = 149
    IDPlayerArmourDamage = 149
    IDCodeBuilder = 150
    IDUpdatePlayerGameType = 151
    IDEmoteList = 152
    IDPositionTrackingDBServerBroadcast = 153
    IDPositionTrackingDbBroadcast = 153
    IDPositionTrackingDBClientRequest = 154
    IDPositionTrackingDbRequest = 154
    IDDebugInfo = 155
    IDPacketViolationWarning = 156
    IDMotionPredictionHints = 157
    IDAnimateEntity = 158
    IDCameraShake = 159
    IDPlayerFog = 160
    IDCorrectPlayerMovePrediction = 161
    IDItemComponent = 162
    IDItemRegistry = 162
    IDFilterText = 163
    IDFilterTextPacket = 163
    IDClientBoundDebugRenderer = 164
    IDDebugRenderer = 164
    IDSyncActorProperty = 165
    IDSyncEntityProperty = 165
    IDAddVolumeEntity = 166
    IDRemoveVolumeEntity = 167
    IDSimulationType = 168
    IDNPCDialogue = 169
    IDNpcDialogue = 169
    IDEduUriResourcePacket = 170
    IDEducationResourceURI = 170
    IDCreatePhoto = 171
    IDUpdateSubChunkBlocks = 172
    IDUpdateSubchunkBlocks = 172
    IDPhotoInfoRequest = 173
    IDSubChunk = 174
    IDSubchunk = 174
    IDSubChunkRequest = 175
    IDSubchunkRequest = 175
    IDClientStartItemCooldown = 176
    IDScriptMessage = 177
    IDCodeBuilderSource = 178
    IDTickingAreasLoadStatus = 179
    IDDimensionData = 180
    IDAgentAction = 181
    IDChangeMobProperty = 182
    IDLessonProgress = 183
    IDRequestAbility = 184
    IDRequestPermissions = 185
    IDToastRequest = 186
    IDUpdateAbilities = 187
    IDUpdateAdventureSettings = 188
    IDDeathInfo = 189
    IDEditorNetwork = 190
    IDFeatureRegistry = 191
    IDServerStats = 192
    IDRequestNetworkSettings = 193
    IDGameTestRequest = 194
    IDGameTestResults = 195
    IDUpdateClientInputLocks = 196
    IDClientCheatAbility = 197
    IDCameraPresets = 198
    IDUnlockedRecipes = 199
    IDPyRpc = 200
    IDChangeModel = 201
    IDStoreBuySucc = 202
    IDNeteaseJson = 203
    IDChangeModelTexture = 204
    IDChangeModelOffset = 205
    IDChangeModelBind = 206
    IDHungerAttr = 207
    IDSetDimensionLocalTime = 208
    IDWithdrawFurnaceXp = 209
    IDSetDimensionLocalWeather = 210
    IDCustomV1 = 223
    IDCombine = 224
    IDVConnection = 225
    IDTransport = 226
    IDCustomV2 = 227
    IDConfirmSkin = 228
    IDTransportNoCompress = 229
    IDMobEffectV2 = 230
    IDMobBlockActorChanged = 231
    IDChangeActorMotion = 232
    IDAnimateEmoteEntity = 233
    IDCameraInstruction = 300
    IDCompressedBiomeDefinitionList = 301
    IDCompressedBiomeDefinitions = 301
    IDTrimData = 302
    IDOpenSign = 303
    IDAgentAnimation = 304
    IDRefreshEntitlements = 305
    IDContainerSetSlot = 306
    IDToggleCrafterSlotRequest = 306
    IDSetPlayerInventoryOptions = 307
    IDSkillActivation = 307
    IDSetHud = 308
    IDAwardAchievement = 309
    IDClientboundCloseForm = 310
    IDServerboundLoadingScreen = 312
    IDJigsawStructureData = 313
    IDCurrentStructureFeature = 314
    IDServerboundDiagnostics = 315
    IDCameraAimAssist = 316
    IDContainerRegistryCleanup = 317
    IDMovementEffect = 318
    IDSetMovementAuthority = 319
    IDCameraAimAssistPresets = 320
    IDClientCameraAimAssist = 321
    IDClientMovementPredictionSync = 322
    IDUpdateClientOptions = 323
    IDPlayerVideoCapture = 324
    IDPlayerUpdateEntityOverrides = 325
    IDPlayerLocation = 326
    IDClientboundControlsScheme = 327
    IDServerScriptDebugDrawer = 328
    IDServerboundPackSettingChange = 329
    IDGraphicsOverrideParameter = 331


# 市场插件同时使用 ``PacketIDS.IDLevelChunk`` 与 ``PacketIDS.BlockActorData``
# 两种写法，这里给所有 ``ID*`` 常量补一个去掉前缀的别名。
for _pid_name in list(dir(PacketIDS)):
    if _pid_name.startswith("ID") and len(_pid_name) > 2:
        _alias = _pid_name[2:]
        if not hasattr(PacketIDS, _alias):
            try:
                setattr(PacketIDS, _alias, getattr(PacketIDS, _pid_name))
            except Exception:
                pass


class Constants(object):
    """Minimal constants stub for ToolDelta plugins."""
    def __init__(self):
        self.PacketIDS = PacketIDS
        self.SysStatus = SysStatus
        self.TextType = TextType
        self.TOOLDELTA_CLASSIC_PLUGIN_PATH = TOOLDELTA_CLASSIC_PLUGIN_PATH
        self.TOOLDELTA_PLUGIN_DATA_DIR = TOOLDELTA_PLUGIN_DATA_DIR
        self.TOOLDELTA_PLUGIN_CFG_DIR = TOOLDELTA_PLUGIN_CFG_DIR
        self.PLUGIN_TYPE_MAPPING = PLUGIN_TYPE_MAPPING


constants = Constants()
