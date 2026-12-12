#pragma once

//  为什么要有这一层：engine 事件（每 tick / 每实体 / 每包）在派发前要先问
//  「这个事件有没有监听者」，没有就直接返回。原实现把这一步放在
//  ⚠ 本层只做**判定**，不碰 GIL / 不碰 handler 表 / 不做 IO。
//  ⚠ 关键安全性质：快路径**只给否定结论**。版本一变，缓存即视为无效，调用方
//    必须回到「取 GIL + 扫描」的慢路径。这样既不会长期丢事件（下次触发就能看到
// （完整说明见 _comment_backup 同名文件）

#include <cstdint>
#include <string>

namespace EventPresenceLogic {

// 线程本地缓存条目：记录「上次查询了哪个事件名、当时的表版本、结论是什么」。
struct Cache {
    const void* name_ptr = nullptr;   // 上次查询的事件名指针
    uint64_t    version  = 0;         // 得出结论时的表版本
    bool        present  = false;     // 结论：该事件有无处理器
    // 上次查询的事件名**内容**。指针相同但内容不同（地址被复用）时必须重扫，
    // 否则会把别的名字的结论当成自己的。
    std::string name;
};

// 缓存是否仍然有效：事件名非空 + 指针相同 + 版本相同 + 内容相同。
// ⚠ 必须比内容：调用点并非都传字符串字面量（engine.trigger 收 std::string、
//    PyArg_ParseTuple("s") 返回新分配缓冲区），同一地址会先后承载不同事件名。
// ⚠ 先判 name 是否为 nullptr —— 否则 `std::string == nullptr` 是 UB。
inline bool CacheValid(const Cache& c, const char* name, uint64_t version) {
    if (!name) return false;
    return c.name_ptr == name && c.version == version && c.name == name;
}

// ★ 无 GIL 快路径判定：仅当缓存有效**且结论为「无监听者」**时返回 true
//   （可安全跳过本次派发，连 GIL 都不取）。
// ⚠ 版本不同即无效 ⇒ 返回 false，调用方回到持 GIL 慢路径重扫。
//   **绝不返回陈旧的否定结论。**
inline bool NoHandlersFast(const Cache& c, const char* name, uint64_t version) {
    if (!CacheValid(c, name, version)) return false;
    return !c.present;
}

// 慢路径（持 GIL 扫描）得出结论后写回缓存。
// name 为 nullptr 时写入空名 —— CacheValid 会因 `!name` 先行拒绝，不会命中。
inline void Store(Cache& c, const char* name, uint64_t version, bool found) {
    c.name_ptr = name;
    c.version  = version;
    c.present  = found;
    c.name.assign(name ? name : "");
}

} // namespace EventPresenceLogic
