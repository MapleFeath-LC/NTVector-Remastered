#!/bin/sh
# ============================================================
#  _heartbeat.sh —— 长命令的「心跳包装器」
#
#  用法:  sh _heartbeat.sh <间隔秒> <描述> <命令> [参数...]
#  例:    sh _heartbeat.sh 15 "OpenSSL 编译" make -j8
#
#  为什么需要它：
#    CMake 的 execute_process 会阻塞到子进程结束，期间不产生任何输出。
#    在 WSL 的 /mnt/*（跨 Windows 文件系统挂载）或 CI 上，OpenSSL 全量构建
#    要几分钟，界面完全静止 —— 用户无法区分「在编译」和「卡死」。
#    本脚本在后台每 <间隔秒> 报一次「已用时」，让安静期有可见进度。
#
#  设计要点：
#    * 心跳写 stderr（不污染命令自身的 stdout）
#    * 主命令的输出**原样透传**（不重定向、不缓冲，保留 make/nmake 自己的进度）
#    * 用 trap 保证任何退出路径都杀掉心跳进程，不留孤儿
#    * 退出码与主命令一致
# ============================================================
set -u

if [ $# -lt 3 ]; then
    echo "用法: $0 <间隔秒> <描述> <命令> [参数...]" >&2
    exit 2
fi

TICK="$1"; shift
WHAT="$1"; shift

# 记录起点（用 SECONDS 内建，避免依赖 date +%s 的可用性差异）
START="${SECONDS:-0}"

# ---------- 后台心跳 ----------
# ⚠️ 必须把心跳放进**独立进程组**，退出时按进程组 kill -TERM。
#    只 `kill $HB_PID` 是不够的：心跳子 shell 当时往往正阻塞在内部的
#    `sleep` 上，杀父 shell 不会连带杀掉那个 sleep 子进程 —— 会留下孤儿
#    （实测确认过，残留一个 sleep 进程）。
#    用 `set -m` 让每条后台作业自成进程组，即可用 `kill -- -PID` 整组清除。
set -m 2>/dev/null || true

(
    elapsed=0
    while :; do
        sleep "$TICK" 2>/dev/null || break
        # 每次多等 TICK 秒；用循环计数而非两次取时间，避免时钟源差异
        elapsed=$((elapsed + TICK))
        printf '    [心跳] %s 仍在进行中...（已 %s 秒）\n' "$WHAT" "$elapsed" >&2
    done
) &
HB_PID=$!
set +m 2>/dev/null || true

# ---------- 确保任何退出都清理心跳 ----------
cleanup() {
    # 先按进程组杀（覆盖内部 sleep 子进程），再兜底按 PID 杀
    kill -TERM -- "-$HB_PID" 2>/dev/null || kill -TERM "$HB_PID" 2>/dev/null
    sleep 0 2>/dev/null || true
    kill -KILL -- "-$HB_PID" 2>/dev/null || kill -KILL "$HB_PID" 2>/dev/null
    wait "$HB_PID" 2>/dev/null || true
}
# EXIT 覆盖正常返回；INT/TERM 覆盖被中断（如用户 Ctrl-C）
trap cleanup EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM

# ---------- 执行真正的命令（输出透传）----------
"$@"
RC=$?

# 结束时报一次总耗时，给用户一个明确的「完成」信号
END="${SECONDS:-$START}"
printf '    [完成] %s 结束，用时约 %s 秒（退出码 %s）\n' \
    "$WHAT" "$((END - START))" "$RC" >&2

exit "$RC"
