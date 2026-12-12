#include "ResourcePacksInfo.h"

// 本类原先只声明了 ID() / Deserializ() 却没有定义，一旦被实例化就是 LNK2001
// （与 2.txt 里 AddPlayer 的失败方式相同）。这里补上定义。

uint32_t ResourcePacksInfo::ID() const
{
    return IDResourcePacksInfo;
}

// 线格式（packet_resource_packs_info）：must_accept -> has_addons -> has_scripts ->
// disable_vibrant_visuals -> world_template -> texture_packs。本类只建模两项，其余按序弃读。
void ResourcePacksInfo::Deserializ(const std::vector<unsigned char>& pack)
{
    BinaryReader br(pack.data(), pack.size(), BinaryReader::borrow);

    br.ReadBool(TexturePackRequired);        // must_accept
    bool hasAddons = false;
    br.ReadBool(hasAddons);                  // has_addons（本类未建模）
    br.ReadBool(HasScripts);                 // has_scripts
}
