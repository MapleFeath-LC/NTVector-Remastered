// ============================================================================
//  event_presence_check.cpp —— Core/EventPresenceLogic.h 的契约表驱动（对照实验）
// ----------------------------------------------------------------------------
//  被测：application/Core/EventPresenceLogic.h（驱动同源 include，非拷贝）
//
//  ⚠ 期望值来源：本层是**新增**逻辑（第 100 轮的无 GIL 快路径），无 Python 真身可
//    AST 派生 ⇒ 下表是人工规格（已在此如实标注），其检测力由
//    tools/event_presence_equiv_test.sh 的两条阳性对照证明。
//
//  退出码：0 = 契约表全过；1 = 有 FAIL
// ============================================================================
#include "EventPresenceLogic.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace EventPresenceLogic;

static int g_total = 0;
static int g_fail  = 0;

static void expect(bool got, bool want, const char* label) {
    ++g_total;
    if (got == want) {
        std::printf("[ OK ] %s\n", label);
    } else {
        ++g_fail;
        std::printf("[FAIL] %s  got=%d want=%d\n", label, (int)got, (int)want);
    }
}

int main() {
    const char* kName = "on_move_delta";
    char buf[32];
    std::strcpy(buf, "on_move_delta");
    const char* kNamePtr = buf;   // 与 kName 指针不同、内容相同

    // 1) 冷缓存（version 0），传入版本 1 ⇒ 未命中 ⇒ 不得走快路径
    {
        Cache c;
        expect(NoHandlersFast(c, kName, 1), false, "冷缓存不 decisive");
    }
    // 2) 缓存有效 + 结论「无监听者」⇒ 允许跳过（唯一为 true 的情形）
    {
        Cache c; Store(c, kName, 7, false);
        expect(NoHandlersFast(c, kName, 7), true, "有效缓存+无监听者 ⇒ 可跳过");
    }
    // 3) 缓存有效 + 结论「有监听者」⇒ 不得跳过
    {
        Cache c; Store(c, kName, 7, true);
        expect(NoHandlersFast(c, kName, 7), false, "有效缓存+有监听者 ⇒ 不得跳过");
    }
    // 4) ★ 核心安全边界：版本变化后不得复用旧结论（否则会「静默丢事件」）
    {
        Cache c; Store(c, kName, 7, false);
        expect(NoHandlersFast(c, kName, 8), false, "版本变化 ⇒ 旧否定结论作废");
    }
    // 5) 版本回退同样作废
    {
        Cache c; Store(c, kName, 7, false);
        expect(NoHandlersFast(c, kName, 3), false, "版本不一致（回退）⇒ 作废");
    }
    // 6) 指针不同 ⇒ 未命中
    {
        Cache c; Store(c, kNamePtr, 7, false);
        expect(NoHandlersFast(c, kName, 7), false, "指针不同 ⇒ 未命中");
    }
    // 7) 指针相同但内容不同（地址被复用）⇒ 未命中
    {
        Cache c;
        c.name_ptr = buf; c.version = 7; c.present = false;
        c.name = "other_event";   // 模拟该地址此前承载的是别的名字
        expect(NoHandlersFast(c, buf, 7), false, "同地址不同内容 ⇒ 未命中");
    }
    // 8) 事件名为 nullptr ⇒ 一律不放行（同时避开 std::string == nullptr 的 UB 路径）
    {
        Cache c; Store(c, kName, 7, false);
        expect(NoHandlersFast(c, nullptr, 7), false, "name=nullptr ⇒ 不放行");
    }
    // 9) CacheValid 独立口径
    {
        Cache c; Store(c, kName, 7, false);
        expect(CacheValid(c, kName, 7), true,  "CacheValid 命中");
        expect(CacheValid(c, kName, 9), false, "CacheValid 版本不符");
    }
    // 10) Store 覆盖旧条目
    {
        Cache c; Store(c, kName, 7, false);
        Store(c, kName, 9, true);
        expect(NoHandlersFast(c, kName, 7), false, "Store 覆盖：旧版本不再命中");
        expect(NoHandlersFast(c, kName, 9), false, "Store 覆盖：新版本有监听者 ⇒ 不跳过");
    }

    std::printf("---- event_presence 契约表：%d 条，FAIL = %d ----\n", g_total, g_fail);
    return g_fail ? 1 : 0;
}
