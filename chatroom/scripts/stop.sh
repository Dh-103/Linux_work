#!/bin/sh
# 停止聊天服务器
# 说明：主进程忽略 SIGTERM，真正处理信号并优雅退出的是功能子进程，
#       所以这里先找到子进程再发 TERM，子进程正常退出后主进程随之结束。
cd "$(dirname "$0")/.." || exit 1

PIDFILE=run/chat.pid
if [ ! -f "$PIDFILE" ]; then
    echo "没有找到 $PIDFILE，服务器可能未启动"
    exit 0
fi

PID=$(cat "$PIDFILE")
if ! kill -0 "$PID" 2>/dev/null; then
    echo "进程 $PID 已不存在，清理 pid 文件"
    rm -f "$PIDFILE"
    exit 0
fi

CHILD=$(pgrep -P "$PID" 2>/dev/null | head -n 1)
if [ -z "$CHILD" ]; then
    CHILD=$(ps -o pid= --ppid "$PID" 2>/dev/null | head -n 1 | tr -d " ")
fi
if [ -n "$CHILD" ]; then
    kill -TERM "$CHILD" 2>/dev/null
else
    kill -INT "$PID" 2>/dev/null
fi

i=0
while kill -0 "$PID" 2>/dev/null; do
    i=$((i + 1))
    if [ "$i" -gt 10 ]; then
        echo "等待超时，强制结束 pid=$PID"
        kill -KILL "$PID" 2>/dev/null
        break
    fi
    sleep 1
done

rm -f "$PIDFILE"
echo "服务器已停止"
