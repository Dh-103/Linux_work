#!/bin/sh
# 加载字符设备驱动并确保 /dev/chatstat 可读
cd "$(dirname "$0")/.." || exit 1

if [ ! -f driver/chatstat.ko ]; then
    echo "未找到 driver/chatstat.ko，请先执行 make driver"
    exit 1
fi

if lsmod | grep -q '^chatstat'; then
    echo "驱动已经加载"
else
    insmod driver/chatstat.ko || exit 1
    sleep 1
fi

if [ ! -e /dev/chatstat ]; then
    MAJOR=$(awk '$2 == "chatstat" {print $1}' /proc/devices)
    if [ -n "$MAJOR" ]; then
        mknod /dev/chatstat c "$MAJOR" 0
    fi
fi

chmod 666 /dev/chatstat 2>/dev/null
echo "驱动已就绪：cat /dev/chatstat 查看统计"
