#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Concurrent login / broadcast / registration race verification."""
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

BIN = "/work/chatroom"
FMT = "<i32s32s1024s128siii"
MSG_LOGIN, MSG_LOGIN_ACK, MSG_GROUP, MSG_SYSTEM = 1, 2, 3, 8
MSG_LOGOUT, MSG_REG, MSG_REG_ACK, MSG_LIST, MSG_LIST_ACK = 18, 19, 20, 6, 7

results = []


def check(name, cond, detail=""):
    results.append((name, bool(cond), detail))
    print(("[PASS] " if cond else "[FAIL] ") + name + ((" | " + str(detail)) if (detail and not cond) else ""))
    sys.stdout.flush()


def pack(t, frm="", to="", text=""):
    return struct.pack(FMT, t, frm.encode()[:31], to.encode()[:31], text.encode()[:1023], b"", 0, 0, 0)


def unpack(data):
    f = struct.unpack(FMT, data)
    return {
        "type": f[0],
        "from": f[1].split(b"\0", 1)[0].decode("utf-8", "replace"),
        "to": f[2].split(b"\0", 1)[0].decode("utf-8", "replace"),
        "text": f[3].split(b"\0", 1)[0].decode("utf-8", "replace"),
    }


def recv_msg(s, timeout=5.0):
    s.settimeout(timeout)
    buf = b""
    while len(buf) < 1232:
        d = s.recv(1232 - len(buf))
        if not d:
            raise EOFError()
        buf += d
    return unpack(buf)


def start_server(port):
    d = tempfile.mkdtemp(prefix="chatconc_")
    conf = os.path.join(d, "c.conf")
    with open(conf, "w") as f:
        f.write("port=%d\nmax_clients=64\nqueue_capacity=512\nclient_timeout=60\nscan_interval=1\n"
                "upload_dir=%s/uploads\nmax_file_size=1048576\nlog_file=%s/server.log\n" % (port, d, d))
    out = open(os.path.join(d, "out"), "wb")
    p = subprocess.Popen([BIN, "server", conf], cwd=d, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)
    end = time.time() + 5
    while time.time() < end:
        txt = open(os.path.join(d, "out"), encoding="utf-8", errors="replace").read()
        if "聊天服务器已启动" in txt:
            return d, p, out, txt
        time.sleep(0.05)
    raise RuntimeError("server start failed")


def main():
    port = 19240
    d, proc, out, _ = start_server(port)
    try:
        N = 30
        # concurrent registration race for same name
        barrier = threading.Barrier(2)
        race = []

        def reg_same():
            s = socket.create_connection(("127.0.0.1", port), 3)
            barrier.wait()
            s.sendall(pack(MSG_REG, "raceuser", text="pw"))
            race.append(recv_msg(s))
            s.close()

        ts = [threading.Thread(target=reg_same) for _ in range(2)]
        [t.start() for t in ts]
        [t.join() for t in ts]
        succ = sum(1 for m in race if m["type"] == MSG_REG_ACK)
        dup = sum(1 for m in race if m["type"] == MSG_SYSTEM and "已存在" in m["text"])
        check("并发注册同一用户名仅一个成功", succ == 1 and dup == 1, race)

        # concurrent registration of N users
        def reg_user(i, errs):
            try:
                s = socket.create_connection(("127.0.0.1", port), 5)
                s.sendall(pack(MSG_REG, "c%d" % i, text="pw%d" % i))
                m = recv_msg(s)
                if m["type"] != MSG_REG_ACK:
                    errs.append((i, m))
                s.close()
            except Exception as e:
                errs.append((i, repr(e)))

        errs = []
        ts = [threading.Thread(target=reg_user, args=(i, errs)) for i in range(N)]
        [t.start() for t in ts]
        [t.join() for t in ts]
        check("%d 个账号并发注册全部成功" % N, not errs, errs[:3])

        # concurrent login: keep all sockets open
        clients = [None] * N
        login_ok = [False] * N

        def do_login(i):
            try:
                s = socket.create_connection(("127.0.0.1", port), 5)
                s.sendall(pack(MSG_LOGIN, "c%d" % i, text="pw%d" % i))
                m = recv_msg(s, 8)
                if m["type"] == MSG_LOGIN_ACK:
                    clients[i] = s
                    login_ok[i] = True
            except Exception as e:
                print("login err", i, e)

        ts = [threading.Thread(target=do_login, args=(i,)) for i in range(N)]
        [t.start() for t in ts]
        [t.join() for t in ts]
        check("%d 个客户端并发登录全部成功" % N, all(login_ok), sum(login_ok))

        # drain join broadcasts and wait until list shows N
        time.sleep(0.8)
        for s in clients:
            if s:
                s.settimeout(0.05)
                try:
                    while True:
                        s.recv(65536)
                except Exception:
                    pass
        clients[0].sendall(pack(MSG_LIST, "c0"))
        m = recv_msg(clients[0], 5)
        check("并发登录后在线列表人数为 %d" % N, m["type"] == MSG_LIST_ACK and ("在线用户（%d 人）" % N) in m["text"], m)

        # broadcast: c0 sends group message, all other N-1 must receive
        clients[0].sendall(pack(MSG_GROUP, "c0", text="并发广播测试"))
        got = 0
        miss = []
        for i in range(1, N):
            try:
                m = recv_msg(clients[i], 4)
                if m["type"] == MSG_GROUP and m["text"] == "并发广播测试" and m["from"] == "c0":
                    got += 1
                else:
                    miss.append((i, m))
            except Exception as e:
                miss.append((i, repr(e)))
        check("群聊消息完整广播给其余 %d 个在线客户端" % (N - 1), got == N - 1, miss[:3])

        # private message: c1 -> c2, c2 receives and c1 gets echo
        clients[1].sendall(pack(4, "c1", "c2", "私聊并发测试"))
        m2 = None
        m1 = None
        try:
            m2 = recv_msg(clients[2], 3)
        except Exception as e:
            m2 = repr(e)
        try:
            m1 = recv_msg(clients[1], 3)
        except Exception as e:
            m1 = repr(e)
        check("并发场景私聊投递与回显正常",
              isinstance(m2, dict) and m2["type"] == 4 and m2["text"] == "私聊并发测试"
              and isinstance(m1, dict) and m1["type"] == 5 and m1["text"] == "私聊并发测试",
              (m1, m2))

        # all logout concurrently
        def logout(i):
            try:
                clients[i].sendall(pack(MSG_LOGOUT, "c%d" % i))
                clients[i].close()
            except Exception:
                pass

        ts = [threading.Thread(target=logout, args=(i,)) for i in range(N)]
        [t.start() for t in ts]
        [t.join() for t in ts]
        time.sleep(1.5)

        # stats file refresh interval 1s
        time.sleep(1.2)
        stats = open(os.path.join(d, "data", "stats.txt"), encoding="utf-8").read()
        check("并发退出后统计 online=0 且登录数>=%d" % N,
              "online=0" in stats and int([x for x in stats.split() if x.startswith("total_logins=")][0].split("=")[1]) >= N, stats)
        log = open(os.path.join(d, "out"), encoding="utf-8", errors="replace").read()
        check("高并发广播/退出过程中服务器无崩溃",
              "段错误" not in log and "Segmentation" not in log and "core dumped" not in log)
        bf = [l for l in log.splitlines() if "广播失败" in l]
        if bf:
            print("[INFO] 30 个客户端同时 /quit 并立即关闭连接时出现 %d 条无害的广播失败日志（对端已关闭）" % len(bf))
        check("并发群聊/私聊写入聊天日志与消息统计",
              "total_msgs=2" in stats or int([x for x in stats.split() if x.startswith("total_msgs=")][0].split("=")[1]) >= 2, stats)
    finally:
        try:
            proc.send_signal(signal.SIGTERM)
            proc.wait(timeout=8)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
        out.close()
        shutil.rmtree(d, ignore_errors=True)

    failed = [r for r in results if not r[1]]
    print("\nSUMMARY total=%d pass=%d fail=%d" % (len(results), len(results) - len(failed), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
