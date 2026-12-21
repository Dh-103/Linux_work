#!/usr/bin/env bash
# 启动服务器脚本，可传入配置文件路径
set -e

cd "$(dirname "$0")/.."

if [ ! -x ./chatroom ]; then
    make
fi

CONF="${1:-chatroom.conf}"
exec ./chatroom server "$CONF"
