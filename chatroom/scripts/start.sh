#!/bin/sh
# 后台启动聊天服务器，pid 写入 run/chat.pid
cd "$(dirname "$0")/.." || exit 1

mkdir -p run logs data
PIDFILE=run/chat.pid

if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
    echo "服务器已在运行，pid=$(cat "$PIDFILE")"
    exit 1
fi

if [ ! -x ./server ]; then
    echo "未找到可执行文件 ./server，请先执行 make"
    exit 1
fi

PORT=${1:-8888}
MAXUSERS=${2:-64}
nohup ./server "$PORT" "$MAXUSERS" < /dev/null >> logs/server.out 2>&1 &
echo $! > "$PIDFILE"
sleep 1

if kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
    echo "服务器已启动，pid=$(cat "$PIDFILE")，监听端口 $PORT，最大在线 $MAXUSERS 人"
    echo "日志文件：logs/server.out"
else
    echo "服务器启动失败，请查看 logs/server.out"
    rm -f "$PIDFILE"
    exit 1
fi
