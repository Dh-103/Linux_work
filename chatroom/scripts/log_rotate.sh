#!/bin/sh
# 日志切割：压缩 N 天前的聊天日志，删除 30 天前的归档
# 用法：sh scripts/log_rotate.sh [天数]，默认 7 天
# 可配合 crontab 每天执行：0 3 * * * /path/to/chatroom/scripts/log_rotate.sh 7
cd "$(dirname "$0")/.." || exit 1

DAYS=${1:-7}
mkdir -p logs

find logs -name 'chat-*.log' -mtime +"$DAYS" -exec gzip -f {} \;
find logs -name 'chat-*.log.gz' -mtime +30 -delete

echo "已压缩 $DAYS 天前的日志，并清理 30 天前的归档"
ls -1 logs | tail -n 10
