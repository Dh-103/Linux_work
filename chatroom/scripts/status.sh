#!/bin/sh
# 查看服务器运行状态、统计信息和最近聊天记录
cd "$(dirname "$0")/.." || exit 1

PIDFILE=run/chat.pid
if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
    PID=$(cat "$PIDFILE")
    echo "状态：运行中，主进程 pid=$PID"
    CHILD=$(pgrep -P "$PID" | head -n 1)
    [ -n "$CHILD" ] && echo "      功能子进程 pid=$CHILD"
else
    echo "状态：未运行"
fi

echo "----- data/stats.txt -----"
cat data/stats.txt 2>/dev/null || echo "（暂无统计文件）"

echo "----- /dev/chatstat -----"
cat /dev/chatstat 2>/dev/null || echo "（未加载驱动或设备不可读）"

echo "----- 最近聊天记录 -----"
LOG=$(ls -1t logs/chat-*.log 2>/dev/null | head -n 1)
if [ -n "$LOG" ]; then
    tail -n 5 "$LOG"
else
    echo "（暂无聊天记录）"
fi
