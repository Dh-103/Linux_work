#!/bin/sh
# 并发压测：同时启动 N 个客户端，各发一条群聊后退出
# 用法：sh scripts/stress_test.sh [IP] [端口] [客户端数量]
cd "$(dirname "$0")/.." || exit 1

IP=${1:-127.0.0.1}
PORT=${2:-8888}
N=${3:-20}

if [ ! -x ./chatroom ]; then
    echo "未找到 ./chatroom，请先执行 make"
    exit 1
fi

echo "开始压测：$N 个客户端 -> $IP:$PORT"
i=1
while [ "$i" -le "$N" ]; do
    (
        # 输入序列：2-注册、用户名、密码，随后 1-登录、用户名、密码，再发消息
        # 账号已存在时注册会失败，但客户端会继续回到菜单，不影响压测
        printf '2\nuser%s\npass%s\n1\nuser%s\npass%s\n我是 user%s 的压测消息\n/list\n/quit\n' \
            "$i" "$i" "$i" "$i" "$i" \
            | ./chatroom client "$IP" "$PORT" > "/tmp/chat_client_$i.log" 2>&1
    ) &
    i=$((i + 1))
done

wait
echo "压测完成，各客户端输出见 /tmp/chat_client_*.log"
echo "服务器侧统计："
cat data/stats.txt 2>/dev/null
