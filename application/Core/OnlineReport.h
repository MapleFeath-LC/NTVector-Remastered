#pragma once

//  OnlineReport —— token 周期续期（与是否连上游戏房间无关）
//
//  只做 /authentication/update：客户端每 5 分钟续期一次，并把新 token 写进
//  client_auth.json 供启动器取用。/get-currency-online 统计上报已移除。
//  首个请求延后到进服收尾后 10 秒，避开建世界最脆弱的窗口。

class OnlineReport {
public:
    // 启动上报线程（幂等）。token 或 user-id 为空时直接跳过（没有可上报的身份）。
    // 调用时机：配置加载完成、Python 运行时启动之后、进入各连接分支之前。
    static void Start();

    // 停止上报线程（幂等，任意线程可调）。用 detach 而不是 join：停止时可能正有
    // 请求卡在自己的超时上，join 会把退出路径拖到秒级；本模块的状态是进程级静态，
    // 线程被 detach 后不存在悬空引用。
    static void Stop();

    // 游戏开始（StartGame 包到达）时调用，唤醒上报线程做首轮刷新。
    // 进服收尾（spawn + 加载屏结束）会再调一次，无害。
    // 可多次调用（重连/多次进服），只认第一次。必须在 Start 之后或之前调用均可。
    static void NotifyGameStarted();
};
