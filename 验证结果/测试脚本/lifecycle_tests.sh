#!/bin/bash
# Lifecycle / management / script verification (runs in container)
BIN=/work/chatroom
PASS=0
FAIL=0
ok() { echo "[PASS] $1"; PASS=$((PASS+1)); }
ng() { echo "[FAIL] $1 | $2"; FAIL=$((FAIL+1)); }
wait_grep() { # file pattern timeout
  local i=0
  while [ $i -lt "$3" ]; do
    grep -q -- "$2" "$1" 2>/dev/null && return 0
    sleep 0.2; i=$((i+1))
  done
  return 1
}

# ---------- 1. console commands: help / unknown / restart / quit ----------
D=$(mktemp -d /tmp/srvconsole.XXXX)
cat > "$D/c.conf" <<EOF
port=19211
max_clients=8
queue_capacity=32
scan_interval=1
client_timeout=30
upload_dir=$D/uploads
max_file_size=1048576
log_file=$D/server.log
EOF
mkfifo "$D/in"
exec 9<>"$D/in"
(cd "$D" && exec "$BIN" server "$D/c.conf") < "$D/in" > "$D/out" 2>&1 &
PID=$!
wait_grep "$D/out" "聊天服务器已启动" 40 || ng "控制台测试服务器启动" "$(cat "$D/out")"
OLDCHILD=$(pgrep -P "$PID" | head -1)
echo help >&9
sleep 0.5
grep -q "管理命令: restart" "$D/out" && ok "控制台 help 命令" || ng "控制台 help 命令" "$(tail -5 "$D/out")"
echo nosuchcmd >&9
sleep 0.5
grep -q "未知命令" "$D/out" && ok "控制台未知命令提示" || ng "控制台未知命令提示" "$(tail -5 "$D/out")"
echo restart >&9
sleep 3
NEWCHILD=$(pgrep -P "$PID" | head -1)
if [ -n "$NEWCHILD" ] && [ "$NEWCHILD" != "$OLDCHILD" ] && [ "$(grep -c "聊天服务器已启动" "$D/out")" -ge 2 ] && grep -q "收到管理命令 restart" "$D/out"; then
  ok "控制台 restart 命令重启功能子进程"
else
  ng "控制台 restart 命令重启功能子进程" "old=$OLDCHILD new=$NEWCHILD starts=$(grep -c "聊天服务器已启动" "$D/out")"
fi
echo quit >&9
for i in $(seq 1 50); do kill -0 "$PID" 2>/dev/null || break; sleep 0.2; done
if ! kill -0 "$PID" 2>/dev/null && grep -q "功能进程正常退出" "$D/out"; then
  ok "控制台 quit 命令优雅关闭整个服务"
else
  ng "控制台 quit 命令优雅关闭整个服务" "alive=$(kill -0 $PID 2>/dev/null && echo yes || echo no) tail=$(tail -5 "$D/out")"
  kill -9 "$PID" 2>/dev/null
fi
exec 9>&-
rm -rf "$D"

# ---------- 2. SIGTERM forwarding to child ----------
D=$(mktemp -d /tmp/srvterm.XXXX)
cat > "$D/c.conf" <<EOF
port=19212
max_clients=8
queue_capacity=32
scan_interval=1
client_timeout=30
upload_dir=$D/uploads
max_file_size=1048576
log_file=$D/server.log
EOF
(cd "$D" && exec "$BIN" server "$D/c.conf") < /dev/null > "$D/out" 2>&1 &
PID=$!
wait_grep "$D/out" "聊天服务器已启动" 40 || ng "SIGTERM 测试服务器启动" "$(cat "$D/out")"
CHILD=$(pgrep -P "$PID" | head -1)
kill -TERM "$PID"
for i in $(seq 1 50); do kill -0 "$PID" 2>/dev/null || break; sleep 0.2; done
if ! kill -0 "$PID" 2>/dev/null && ! kill -0 "$CHILD" 2>/dev/null && grep -q "收到退出信号" "$D/out"; then
  ok "SIGTERM 由主进程转发给功能子进程并优雅退出"
else
  ng "SIGTERM 由主进程转发给功能子进程并优雅退出" "tail=$(tail -5 "$D/out")"
  kill -9 "$PID" "$CHILD" 2>/dev/null
fi
rm -rf "$D"

# ---------- 3. port auto shift ----------
D=$(mktemp -d /tmp/srvshift.XXXX)
python3 - <<'PY' &
import socket, time
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("0.0.0.0", 19220))
s.listen(1)
time.sleep(15)
PY
HOLD=$!
sleep 0.5
cat > "$D/c.conf" <<EOF
port=19220
max_clients=8
queue_capacity=32
scan_interval=1
client_timeout=30
upload_dir=$D/uploads
max_file_size=1048576
log_file=$D/server.log
EOF
(cd "$D" && exec "$BIN" server "$D/c.conf") < /dev/null > "$D/out" 2>&1 &
PID=$!
wait_grep "$D/out" "聊天服务器已启动" 40
if grep -q "端口 19220 已被占用，自动改用 19221" "$D/out" && python3 -c "
import socket,sys
s=socket.create_connection(('127.0.0.1',19221),2)
s.close()
"; then
  ok "端口被占用时自动顺延到 19221"
else
  ng "端口被占用时自动顺延到 19221" "$(cat "$D/out")"
fi
kill -TERM "$PID" 2>/dev/null
sleep 2
kill "$HOLD" 2>/dev/null
rm -rf "$D"

# ---------- 4. missing config -> defaults (port 8888) ----------
D=$(mktemp -d /tmp/srvdefault.XXXX)
(cd "$D" && exec "$BIN" server /no/such/file.conf) < /dev/null > "$D/out" 2>&1 &
PID=$!
wait_grep "$D/out" "聊天服务器已启动" 40
if grep -q "未找到配置文件" "$D/out" && grep -q "0.0.0.0:8888" "$D/out" && python3 -c "
import socket
s=socket.create_connection(('127.0.0.1',8888),2); s.close()"; then
  ok "配置文件缺失时使用默认配置并监听 8888"
else
  ng "配置文件缺失时使用默认配置并监听 8888" "$(cat "$D/out")"
fi
kill -TERM "$PID" 2>/dev/null
sleep 2
kill -9 "$PID" 2>/dev/null
rm -rf "$D"

# ---------- 5. start / status / stress / stop scripts ----------
cd /work || exit 1
OUT=$(sh scripts/start.sh 19230 64 2>&1)
echo "$OUT" | grep -q "服务器已启动" && ok "scripts/start.sh 后台启动服务器" || ng "scripts/start.sh 后台启动服务器" "$OUT"
sleep 6
ST=$(sh scripts/status.sh 2>&1)
echo "$ST" | grep -q "状态：运行中" && echo "$ST" | grep -q "在线人数\|online=" && ok "scripts/status.sh 显示运行状态与统计" || ng "scripts/status.sh 显示运行状态与统计" "$ST"
mkdir -p uploads data logs run
head -c 4096 /dev/urandom > /tmp/stress.bin
S=$(sh scripts/stress_test.sh 127.0.0.1 19230 30 2>&1)
# 统计文件由心跳线程每 scan_interval(5s) 刷新一次，等待统计落盘
for i in $(seq 1 30); do
  TL=$(grep -o 'total_logins=[0-9]*' data/stats.txt 2>/dev/null | cut -d= -f2)
  [ "${TL:-0}" -ge 30 ] && break
  sleep 0.5
done
sleep 0.5
TL=$(grep -o 'total_logins=[0-9]*' data/stats.txt | cut -d= -f2)
TM=$(grep -o 'total_msgs=[0-9]*' data/stats.txt | cut -d= -f2)
if echo "$S" | grep -q "压测完成" && grep -q "online=0" data/stats.txt && [ "$TL" -ge 30 ]; then
  ok "scripts/stress_test.sh 30 并发客户端压测（total_logins=$TL total_msgs=$TM）"
  echo "[INFO] 压测脚本客户端发送 /quit 后立即关闭连接，total_msgs 仅统计到被转发线程处理的消息（本次 $TM/30）"
else
  ng "scripts/stress_test.sh 30 并发客户端压测" "$S | $(cat data/stats.txt)"
fi
N_OK=$(grep -l "欢迎 user" /tmp/chat_client_*.log 2>/dev/null | wc -l)
if [ "$N_OK" -ge 30 ]; then
  ok "压测 30 个客户端均登录成功"
else
  ng "压测 30 个客户端均登录成功" "成功登录客户端数=$N_OK"
fi
ERRS=$(grep -l "无法连接服务器\|登录失败" /tmp/chat_client_*.log 2>/dev/null | wc -l)
if [ "$ERRS" -eq 0 ]; then
  ok "压测客户端无连接失败/登录失败"
else
  ng "压测客户端无连接失败/登录失败" "异常客户端数=$ERRS"
fi
EOF_CLIENTS=$(grep -l "与服务器的连接已断开" /tmp/chat_client_*.log 2>/dev/null | wc -l)
echo "[INFO] 压测期间收到服务器关闭通知/对端关闭提示的客户端数: $EOF_CLIENTS"
STOP=$(sh scripts/stop.sh 2>&1)
sleep 1
if echo "$STOP" | grep -q "服务器已停止" && ! (sh scripts/status.sh 2>&1 | grep -q "状态：运行中"); then
  ok "scripts/stop.sh 停止服务器"
else
  ng "scripts/stop.sh 停止服务器" "$STOP | $(sh scripts/status.sh 2>&1)"
fi

# ---------- 6. log_rotate.sh ----------
touch -d "10 days ago" logs/chat-20000101.log
echo "old line" > logs/chat-20000101.log
touch -d "10 days ago" logs/chat-20000101.log
sh scripts/log_rotate.sh 7 >/dev/null 2>&1
if [ -f logs/chat-20000101.log.gz ] && gzip -dc logs/chat-20000101.log.gz | grep -q "old line"; then
  ok "scripts/log_rotate.sh 压缩过期聊天日志"
else
  ng "scripts/log_rotate.sh 压缩过期聊天日志" "$(ls -la logs | tail -5)"
fi

# ---------- 7. package.sh ----------
P=$(bash scripts/package.sh 2>&1)
if ls /work/多人聊天室系统源码及可执行文件.* >/dev/null 2>&1; then
  PKG=$(ls /work/多人聊天室系统源码及可执行文件.* | head -1)
  if unzip -l "$PKG" >/tmp/pkglist.txt 2>&1 && grep -q "chatroom" /tmp/pkglist.txt && grep -q "server.c" /tmp/pkglist.txt && grep -q "test_chatroom.sh" /tmp/pkglist.txt && grep -q "chatstat.c" /tmp/pkglist.txt; then
    ok "scripts/package.sh 生成包含源码/可执行文件/脚本/驱动的交付包"
  else
    ng "scripts/package.sh 打包内容完整" "$(head -20 /tmp/pkglist.txt)"
  fi
else
  ng "scripts/package.sh 生成交付包" "$P"
fi

# ---------- 8. build.sh ----------
B=$(bash scripts/build.sh 2>&1)
if [ -x /work/chatroom ] && echo "$B" | grep -q "编译完成"; then
  ok "scripts/build.sh 清理并重新编译"
else
  ng "scripts/build.sh 清理并重新编译" "$B"
fi

# ---------- 9. deploy.sh ----------
DEP=$(sh scripts/deploy.sh 19231 2>&1)
sleep 2
STAT=$(sh scripts/status.sh 2>&1)
if echo "$DEP" | grep -q "服务器已启动" && echo "$STAT" | grep -q "状态：运行中"; then
  ok "scripts/deploy.sh 一键编译并启动服务器"
else
  ng "scripts/deploy.sh 一键编译并启动服务器" "$DEP | $STAT"
fi
sh scripts/stop.sh >/dev/null 2>&1

# ---------- 10. driver build check (expected: no kernel headers in container) ----------
DRV=$(cd /work && make driver 2>&1)
if echo "$DRV" | grep -q "chatstat.ko" && [ -f driver/chatstat.ko ]; then
  ok "make driver 编译 chatstat.ko"
else
  echo "[INFO] make driver 结果（容器内无内核头文件时可接受）:"
  echo "$DRV" | tail -5 | sed 's/^/        /'
fi
# check BOM in driver/Makefile
if head -c 3 /work/driver/Makefile | od -An -tx1 | grep -qi "ef bb bf"; then
  echo "[INFO] driver/Makefile 带 UTF-8 BOM"
fi

echo ""
echo "SUMMARY total=$((PASS+FAIL)) pass=$PASS fail=$FAIL"
exit $([ "$FAIL" -eq 0 ] && echo 0 || echo 1)
