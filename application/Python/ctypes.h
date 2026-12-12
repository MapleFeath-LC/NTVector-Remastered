#pragma once
// `init_ctypes` 从未定义也从未调用（decl_def_scan 的 FAIL 项），保留声明只会
// 让下一次链接错误看起来像是「漏了实现」。需要 ctypes 初始化时再按需补真身。