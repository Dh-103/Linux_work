#!/usr/bin/env bash
# 启动客户端脚本：./scripts/run_client.sh [服务器IP] [端口]
set -e

cd "$(dirname "$0")/.."

if [ ! -x ./chatroom ]; then
    make
fi

IP="${1:-127.0.0.1}"
PORT="${2:-8888}"
exec ./chatroom client "$IP" "$PORT"
