#!/bin/sh
# 后台启动聊天服务器，pid 写入 run/chat.pid
# 用法：sh scripts/start.sh [端口] [最大在线人数]
cd "$(dirname "$0")/.." || exit 1

mkdir -p run logs data uploads
PIDFILE=run/chat.pid

if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
    echo "服务器已在运行，pid=$(cat "$PIDFILE")"
    exit 1
fi

if [ ! -x ./chatroom ]; then
    echo "未找到可执行文件 ./chatroom，请先执行 make"
    exit 1
fi

PORT=${1:-8888}
MAXUSERS=${2:-64}

# 以 chatroom.conf 为模板生成本次运行用的配置（端口与最大在线人数可覆盖）
CONF=run/chatroom.run.conf
sed -e "s/^port=.*/port=$PORT/" -e "s/^max_clients=.*/max_clients=$MAXUSERS/" \
    chatroom.conf > "$CONF" 2>/dev/null
if [ ! -s "$CONF" ]; then
    printf 'port=%s\nmax_clients=%s\n' "$PORT" "$MAXUSERS" > "$CONF"
fi

nohup ./chatroom server "$CONF" < /dev/null >> logs/server.out 2>&1 &
echo $! > "$PIDFILE"
sleep 1

if kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
    echo "服务器已启动，pid=$(cat "$PIDFILE")，配置端口 $PORT，最大在线 $MAXUSERS 人"
    echo "实际监听端口请看日志：logs/server.out（端口被占用时会自动顺延）"
else
    echo "服务器启动失败，请查看 logs/server.out"
    rm -f "$PIDFILE"
    exit 1
fi
