#!/bin/sh
# 卸载字符设备驱动
if lsmod | grep -q '^chatstat'; then
    rmmod chatstat && echo "驱动已卸载"
else
    echo "驱动未加载"
fi
rm -f /dev/chatstat
