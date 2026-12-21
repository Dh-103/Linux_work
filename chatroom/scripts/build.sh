#!/usr/bin/env bash
# 编译脚本：清理后重新编译，生成单个可执行文件 chatroom
set -e

cd "$(dirname "$0")/.."

make clean
make

echo "编译完成：$(pwd)/chatroom"
