#pragma once

#ifdef _WIN32
#include <windows.h>
#include <string>
#include <atomic>
#include <thread>

namespace NtUniSDK {
    class INtUniSdkGamerInterface;
    class __declspec(dllimport) SdkMgr {
    public:
        static bool init(const char* reserved, const char* version);
        static INtUniSdkGamerInterface* getInst();
        static void uninit();
    };
}

class NtUniSdkBase
{
public:
    NtUniSdkBase();
    virtual ~NtUniSdkBase();

    // 初始化并登录（回调驱动，不阻塞）。参数依次为 gameId（如 "x19"）、
    // logKey（日志密钥）、version（SDK 协议版本，默认 "3.1.4"）。
    bool doLogin();

    // 登出
    void doLogout();

    // 读取登录信息（登录成功后有效）
    const char* getSauth()      const;
    const char* getAccessToken() const;
    const char* getUid()         const;
    const char* getHostId()      const;
    const char* getAid()         const;
    const char* getLoginJson()   const;
    const char* getStr(const char* key) const;

    // 扩展能力（JSON 透传给 SDK）
    void extendFunc(const char* json);

    // 是否已登录
    bool isLoggedIn() const { return m_loggedIn; }

protected:
    // ====== 子类重写这些回调 ======
    virtual void onInitFinish(int code) {}
    virtual void onLogin(int code) {}
    virtual void onLogout(int code) {}
    virtual void onExtendFunc(const char* json) {}
    virtual void onLog(const char* msg) {}
    virtual void onCheckOrder(void* orderInfo) {}
    virtual void onCompactViewClosed(int code) {}

private:
    // vtable 函数签名
    using fn_NTLogHook = void(__fastcall*)(void*, void(__cdecl*)(const char*));
    using fn_setDelegate = void(__fastcall*)(void*, void*);
    using fn_getChannel = const char* (__fastcall*)(void*);
    using fn_getPropStr = const char* (__fastcall*)(void*, const char*);
    using fn_setPropStr = void(__fastcall*)(void*, const char*, const char*);
    using fn_setPropPtr = void(__fastcall*)(void*, const char*, void*);
    using fn_commitInit = void(__fastcall*)(void*);
    using fn_ntLogin = void(__fastcall*)(void*);
    using fn_ntLogout = void(__fastcall*)(void*);
    using fn_ntExtendFunc = void(__fastcall*)(void*, const char*);
    using fn_ntRunLoop = void(__fastcall*)(void*, float);
    using fn_ntCleanup = void(__fastcall*)(void*);

    // SDK 内部调用封装（下标见各转发）
    struct Sdk {
        void* inst = nullptr;
        void** vt = nullptr;
        bool ok() const { return inst && vt; }

        // S58：所有转发都先判 ok()（inst 与 vt 同时有效），
        // 避免 SDK 初始化失败（inst/vt 为空）时对空虚表取值/调用。
        void        setLogHook(void(__cdecl* f)(const char*)) { if (!ok()) return; ((fn_NTLogHook)vt[0])(inst, f); }
        void        setDelegate(void* d) { if (!ok()) return; ((fn_setDelegate)vt[2])(inst, d); }
        const char* getChannel() { return ok() ? ((fn_getChannel)vt[5])(inst) : nullptr; }
        const char* getStr(const char* k) { return ok() ? ((fn_getPropStr)vt[12])(inst, k) : nullptr; }
        void        setStr(const char* k, const char* v) { if (!ok()) return; ((fn_setPropStr)vt[13])(inst, k, v); }
        void        setPtr(const char* k, void* v) { if (!ok()) return; ((fn_setPropPtr)vt[29])(inst, k, v); }
        void        commitInit() { if (!ok()) return; ((fn_commitInit)vt[14])(inst); }
        void        ntLogin() { if (!ok()) return; ((fn_ntLogin)vt[15])(inst); }
        void        ntLogout() { if (!ok()) return; ((fn_ntLogout)vt[17])(inst); }
        void        ntExtend(const char* json) { if (!ok()) return; ((fn_ntExtendFunc)vt[19])(inst, json); }
        void        ntRunLoop(float dt) { if (!ok()) return; ((fn_ntRunLoop)vt[20])(inst, dt); }
        void        ntCleanup() { if (!ok()) return; ((fn_ntCleanup)vt[27])(inst); }
    };

    Sdk m_sdk;

    std::atomic<bool> m_initDone{ false };
    std::atomic<bool> m_loggedIn{ false };
    std::atomic<bool> m_Logout{ false };
    std::atomic<int>  m_loginCode{ -1 };

    // delegate 调度表（32 项，跨平台 ABI 对齐）
    void* m_delVtbl[32];
    struct FakeDelegate { void** vtbl; };
    FakeDelegate m_delegate;

    // 全局日志钩子（必须静态：SDK 接口限制）
    // 全局实例指针：SDK 的回调线程与主线程并发访问，必须原子化
    // （S58：原来是裸指针，构造/析构与回调线程之间是数据竞争）。
    static std::atomic<NtUniSdkBase*> s_instance;
    static void __cdecl s_logHook(const char* msg);

    // delegate 回调路由（静态 → 实例虚函数）
    static void __fastcall s_del_onInitFinish(void* self, int code);
    static void __fastcall s_del_onLoginFinish(void* self, int code);
    static void __fastcall s_del_onLogoutFinish(void* self, int code);
    static void __fastcall s_del_onCheckOrder(void* self, void* orderInfo);
    static void __fastcall s_del_onExtendFunc(void* self, void* p);
    static void __fastcall s_del_onLog(void* self, const char* msg);
    static void __fastcall s_del_onCompactViewClosed(void* self, int code);
    static void __fastcall s_del_noop(void* self);
};

#endif // _WIN32