#!/bin/sh
# 一键部署：清理 -> 编译主程序 -> 可选编译驱动 -> 启动
cd "$(dirname "$0")/.." || exit 1

echo "==> 检查 SQLite3 开发包"
if ! echo '#include <sqlite3.h>' | gcc -E - >/dev/null 2>&1; then
    echo "    缺少 libsqlite3-dev，请执行: sudo apt install libsqlite3-dev"
    exit 1
fi

echo "==> 清理并编译主程序"
make clean >/dev/null 2>&1
make || exit 1

mkdir -p logs data run uploads

if [ -d "/lib/modules/$(uname -r)/build" ]; then
    echo "==> 编译字符设备驱动"
    if make driver >/dev/null 2>&1; then
        echo "    driver/chatstat.ko 编译完成"
    else
        echo "    驱动编译失败（不影响主程序运行）"
    fi
else
    echo "==> 未找到内核头文件，跳过驱动编译"
fi

echo "==> 启动服务器"
sh scripts/start.sh "${1:-8888}"
