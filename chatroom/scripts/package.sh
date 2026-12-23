#!/usr/bin/env bash
# 打包脚本：把多个 .c/.h、Makefile、配置文件、脚本和可执行文件打成压缩包
set -e

cd "$(dirname "$0")/.."

make

NAME="多人聊天室系统源码及可执行文件"
FILES="main.c main_core.c server.c client.c config.c log.c list.c queue.c storage.c thread_map.c chat.h main_core.h config.h log.h list.h queue.h storage.h thread_map.h Makefile chatroom.conf chatroom scripts driver"

rm -f "$NAME.rar" "$NAME.zip"

if command -v rar >/dev/null 2>&1; then
    rar a -r "$NAME.rar" $FILES
    echo "已生成：$(pwd)/$NAME.rar"
else
    if command -v zip >/dev/null 2>&1; then
        zip -r "$NAME.zip" $FILES
        echo "未安装 rar，已生成 zip：$(pwd)/$NAME.zip"
    else
        tar -czf "$NAME.tar.gz" $FILES
        echo "未安装 rar/zip，已生成 tar.gz：$(pwd)/$NAME.tar.gz"
    fi
fi
