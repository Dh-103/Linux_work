#!/usr/bin/env bash
# 自动化测试脚本：
#   1. 启动服务器
#   2. 启动两个客户端 alice、bob，验证群聊、私聊、在线列表
#   3. 验证客户端退出
#   4. 验证功能子进程重启（SIGUSR2 与 kill -9）
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

make >/dev/null || { echo "[FAIL] 编译失败"; exit 1; }

TMP="$(mktemp -d)"
PORT=18888
SPID=""
APID=""
BPID=""

cleanup() {
    [ -n "$APID" ] && kill -9 "$APID" 2>/dev/null
    [ -n "$BPID" ] && kill -9 "$BPID" 2>/dev/null
    if [ -n "$SPID" ]; then
        kill -TERM "$SPID" 2>/dev/null
        wait "$SPID" 2>/dev/null
    fi
    exec 3>&- 4>&- 5>&- 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT

fail() {
    echo "[FAIL] $1"
    echo "----- server.out -----"
    cat "$TMP/server.out" 2>/dev/null
    echo "----- alice.out -----"
    cat "$TMP/alice.out" 2>/dev/null
    echo "----- bob.out -----"
    cat "$TMP/bob.out" 2>/dev/null
    exit 1
}

pass() {
    echo "[PASS] $1"
}

check_grep() {
    if ! grep -q -- "$2" "$1"; then
        fail "$3（未在 $(basename "$1") 中找到: $2）"
    fi
    pass "$3"
}

# 测试用配置
CONF="$TMP/test.conf"
cat > "$CONF" <<EOF
port=$PORT
max_clients=8
queue_capacity=64
client_timeout=60
scan_interval=2
upload_dir=$TMP/uploads
max_file_size=1048576
log_file=$TMP/server.log
EOF

# 准备测试文件（二进制内容，模拟图片）
head -c 8192 /dev/urandom > "$TMP/cat.png"
head -c 4096 /dev/urandom > "$TMP/dog.png"

mkfifo "$TMP/alice.in" "$TMP/bob.in" "$TMP/server.in"
exec 3<>"$TMP/alice.in"
exec 4<>"$TMP/bob.in"
exec 5<>"$TMP/server.in"

./chatroom server "$CONF" < "$TMP/server.in" > "$TMP/server.out" 2>&1 &
SPID=$!
sleep 1
grep -q "聊天服务器已启动" "$TMP/server.out" || fail "服务器未能启动"
pass "服务器启动成功"

# 客户端 alice（在 TMP 目录下运行，下载文件保存到 $TMP/download）
( cd "$TMP" && exec "$ROOT/chatroom" client 127.0.0.1 "$PORT" ) \
    < "$TMP/alice.in" > "$TMP/alice.out" 2>&1 &
APID=$!
sleep 0.4
# 先注册 alice/123456（已注册过时服务器会返回“已存在”，客户端回到菜单继续）
echo "2" >&3
sleep 0.2
echo "alice" >&3
sleep 0.2
echo "123456" >&3
sleep 0.5
# 再登录
echo "1" >&3
sleep 0.2
echo "alice" >&3
sleep 0.2
echo "123456" >&3
sleep 0.6

# 客户端 bob
( cd "$TMP" && exec "$ROOT/chatroom" client 127.0.0.1 "$PORT" ) \
    < "$TMP/bob.in" > "$TMP/bob.out" 2>&1 &
BPID=$!
sleep 0.4
echo "2" >&4
sleep 0.2
echo "bob" >&4
sleep 0.2
echo "123456" >&4
sleep 0.5
echo "1" >&4
sleep 0.2
echo "bob" >&4
sleep 0.2
echo "123456" >&4
sleep 0.7

# 群聊
echo "大家好" >&3
sleep 0.5
# 私聊
echo "/to bob 悄悄话" >&3
sleep 0.5
# 在线列表
echo "/list" >&4
sleep 0.7

check_grep "$TMP/alice.out" "欢迎 alice" "alice 登录成功"
check_grep "$TMP/bob.out" "欢迎 bob" "bob 登录成功"
check_grep "$TMP/alice.out" "用户 bob 进入聊天室" "上线广播"
check_grep "$TMP/bob.out" "\[群聊\] alice: 大家好" "群聊转发"
check_grep "$TMP/bob.out" "\[私聊\] alice: 悄悄话" "私聊投递"
check_grep "$TMP/alice.out" "\[私聊->bob\] 悄悄话" "私聊回显"
check_grep "$TMP/bob.out" "在线用户（2 人）" "在线用户列表"

# 群发文件（图片）：alice 上传，bob 收到通知并下载
echo "/sendfile $TMP/cat.png" >&3
sleep 2
check_grep "$TMP/alice.out" "上传成功：cat.png" "群发文件上传成功"
check_grep "$TMP/bob.out" "用户 alice 上传了文件 cat.png" "群发文件通知"
echo "/get cat.png" >&4
sleep 2
check_grep "$TMP/bob.out" "下载完成：download/cat.png" "群发文件下载完成"
if cmp -s "$TMP/cat.png" "$TMP/download/cat.png"; then
    pass "群发文件内容一致"
else
    fail "群发文件下载内容与源文件不一致"
fi

# 定向发送（图片）：alice 发给 bob
echo "/imgto bob $TMP/dog.png" >&3
sleep 2
check_grep "$TMP/alice.out" "上传成功：dog.png" "定向文件上传成功"
check_grep "$TMP/bob.out" "向你发送了文件 dog.png" "定向文件通知"
echo "/get dog.png" >&4
sleep 2
check_grep "$TMP/bob.out" "下载完成：download/dog.png" "定向文件下载完成"
if cmp -s "$TMP/dog.png" "$TMP/download/dog.png"; then
    pass "定向文件内容一致"
else
    fail "定向文件下载内容与源文件不一致"
fi

# 退出登录
echo "/quit" >&3
sleep 0.5
check_grep "$TMP/server.out" "用户 alice 退出聊天室" "客户端退出登录"
grep -q "用户 alice 离开聊天室" "$TMP/bob.out" && pass "下线广播"

# 功能子进程重启测试（SIGUSR2）
kill -USR2 "$SPID" 2>/dev/null
sleep 3
check_grep "$TMP/server.out" "功能进程请求重启" "SIGUSR2 请求重启"
COUNT=$(grep -c "聊天服务器已启动" "$TMP/server.out")
if [ "$COUNT" -lt 2 ]; then
    fail "重启后未重新监听（启动次数 $COUNT）"
fi
pass "主进程重新拉起功能子进程"

# 模拟子进程崩溃（kill -9），验证主进程自动重启
CPID=$(sed -n 's/.*功能进程 pid=\([0-9][0-9]*\).*/\1/p' "$TMP/server.out" | tail -1)
if [ -n "$CPID" ]; then
    kill -9 "$CPID" 2>/dev/null
    sleep 2
    COUNT=$(grep -c "聊天服务器已启动" "$TMP/server.out")
    if [ "$COUNT" -lt 3 ]; then
        fail "子进程被 kill -9 后未自动重启（启动次数 $COUNT）"
    fi
    pass "功能子进程崩溃后自动重启"
else
    fail "无法从日志中解析功能子进程 pid"
fi

echo "全部测试通过！"
exit 0
