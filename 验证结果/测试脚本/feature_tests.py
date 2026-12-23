#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Chatroom raw-protocol feature & boundary tests (runs inside Linux container)."""
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

BIN = "/work/chatroom"

MSG_LOGIN = 1
MSG_LOGIN_ACK = 2
MSG_GROUP = 3
MSG_PRIVATE = 4
MSG_PRIVATE_ECHO = 5
MSG_LIST = 6
MSG_LIST_ACK = 7
MSG_SYSTEM = 8
MSG_HEARTBEAT = 9
MSG_FILE_META = 10
MSG_FILE_READY = 11
MSG_FILE_DATA = 12
MSG_FILE_END = 13
MSG_FILE_ACK = 14
MSG_FILE_REJECT = 15
MSG_FILE_GET = 16
MSG_FILE_NOTIFY = 17
MSG_LOGOUT = 18
MSG_REG = 19
MSG_REG_ACK = 20

FMT = "<i32s32s1024s128siii"
assert struct.calcsize(FMT) == 1232

results = []


def check(name, cond, detail=""):
    results.append((name, bool(cond), detail))
    print(("[PASS] " if cond else "[FAIL] ") + name + ((" | " + detail) if (detail and not cond) else ""))
    sys.stdout.flush()


def pack(mtype, frm="", to="", text="", fname="", fsize=0, seq=0, clen=0, raw_text=None):
    tb = text.encode("utf-8") if raw_text is None else raw_text
    return struct.pack(
        FMT,
        mtype,
        frm.encode("utf-8")[:31],
        to.encode("utf-8")[:31],
        tb[:1024],
        fname.encode("utf-8")[:127],
        fsize,
        seq,
        clen,
    )


def unpack(data):
    fields = struct.unpack(FMT, data)
    return {
        "type": fields[0],
        "from": fields[1].split(b"\0", 1)[0].decode("utf-8", "replace"),
        "to": fields[2].split(b"\0", 1)[0].decode("utf-8", "replace"),
        "text_raw": fields[3],
        "text": fields[3].split(b"\0", 1)[0].decode("utf-8", "replace"),
        "file_name": fields[4].split(b"\0", 1)[0].decode("utf-8", "replace"),
        "file_size": fields[5],
        "chunk_seq": fields[6],
        "chunk_len": fields[7],
    }


def recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("connection closed")
        buf += chunk
    return buf


def recv_msg(sock, timeout=3.0):
    sock.settimeout(timeout)
    return unpack(recv_exact(sock, 1232))


def send_msg(sock, mtype, **kw):
    sock.sendall(pack(mtype, **kw))


def is_closed(sock, timeout=2.0):
    sock.settimeout(timeout)
    try:
        data = sock.recv(16)
        return data == b""
    except socket.timeout:
        return False
    except (ConnectionResetError, OSError):
        return True


class Server:
    def __init__(self, port, extra_conf=None, cwd=None):
        self.port = port
        self.dir = cwd or tempfile.mkdtemp(prefix="chatsrv_")
        self.conf = os.path.join(self.dir, "server.conf")
        cfg = {
            "port": str(port),
            "max_clients": "16",
            "queue_capacity": "64",
            "heartbeat_interval": "15",
            "client_timeout": "60",
            "scan_interval": "1",
            "upload_dir": os.path.join(self.dir, "uploads"),
            "max_file_size": str(2 * 1024 * 1024),
            "log_file": os.path.join(self.dir, "server.log"),
        }
        if extra_conf:
            cfg.update(extra_conf)
        with open(self.conf, "w", encoding="utf-8") as f:
            for k, v in cfg.items():
                f.write("%s=%s\n" % (k, v))
        self.out_path = os.path.join(self.dir, "server.out")
        self.out = open(self.out_path, "wb")
        self.proc = subprocess.Popen(
            [BIN, "server", self.conf],
            cwd=self.dir,
            stdin=subprocess.PIPE,
            stdout=self.out,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        self.wait_ready()

    def log_text(self):
        try:
            with open(self.out_path, "r", encoding="utf-8", errors="replace") as f:
                return f.read()
        except OSError:
            return ""

    def wait_ready(self, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            if "聊天服务器已启动" in self.log_text():
                return True
            time.sleep(0.05)
        raise RuntimeError("server not ready:\n" + self.log_text())

    def child_pid(self):
        out = subprocess.check_output(["pgrep", "-P", str(self.proc.pid)], text=True).strip()
        return int(out.splitlines()[0])

    def stop(self):
        if self.proc.poll() is None:
            try:
                self.proc.send_signal(signal.SIGTERM)
                self.proc.wait(timeout=8)
            except Exception:
                try:
                    self.proc.kill()
                except Exception:
                    pass
        try:
            self.out.close()
        except Exception:
            pass

    def cleanup(self):
        self.stop()
        shutil.rmtree(self.dir, ignore_errors=True)


def connect(port, timeout=3.0):
    s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    return s


def register(port, name, pw):
    s = connect(port)
    send_msg(s, MSG_REG, frm=name, text=pw)
    m = recv_msg(s)
    return s, m


def login(port, name, pw, expect_ok=True):
    s = connect(port)
    send_msg(s, MSG_LOGIN, frm=name, text=pw)
    m = recv_msg(s)
    if m["type"] != MSG_LOGIN_ACK:
        return s, m
    # consume join broadcast
    try:
        recv_msg(s, 1.0)
    except Exception:
        pass
    return s, m


def drain(sock, timeout=0.25):
    msgs = []
    while True:
        try:
            msgs.append(recv_msg(sock, timeout))
        except (socket.timeout, EOFError, OSError):
            break
    return msgs


def upload_raw(sock, name, target, fname, payload, limit_chunks=None, send_end=True, corrupt_size=None):
    send_msg(sock, MSG_FILE_META, frm=name, to=target, fname=fname, fsize=len(payload) if corrupt_size is None else corrupt_size)
    m = recv_msg(sock)
    if m["type"] != MSG_FILE_READY:
        return m, None
    stored = m["file_name"]
    seq = 0
    off = 0
    while off < len(payload):
        chunk = payload[off:off + 1024]
        if limit_chunks is not None and seq >= limit_chunks:
            break
        send_msg(sock, MSG_FILE_DATA, frm=name, to=target, fname=fname, fsize=len(payload),
                 seq=seq, clen=len(chunk), raw_text=chunk)
        seq += 1
        off += len(chunk)
    if send_end:
        send_msg(sock, MSG_FILE_END, frm=name, to=target, fname=fname, fsize=len(payload), seq=seq)
    ack = None
    if send_end:
        try:
            ack = recv_msg(sock, 5.0)
        except Exception:
            ack = None
    return stored, ack


def download_raw(sock, name, fname):
    send_msg(sock, MSG_FILE_GET, frm=name, fname=fname)
    data = bytearray()
    expect = None
    seq_expect = 0
    while True:
        m = recv_msg(sock, 5.0)
        if m["type"] == MSG_FILE_META:
            expect = m["file_size"]
        elif m["type"] == MSG_FILE_DATA:
            if m["chunk_seq"] != seq_expect:
                return None, "seq mismatch"
            seq_expect += 1
            data.extend(m["text_raw"][:m["chunk_len"]])
        elif m["type"] == MSG_FILE_END:
            return bytes(data), None
        elif m["type"] == MSG_SYSTEM:
            return None, m["text"]
        else:
            # ignore other asynchronous messages
            continue


def test_auth_and_chat(srv):
    port = srv.port
    # --- register / login ---
    s, m = register(port, "u1", "pw1")
    check("注册新账号成功", m["type"] == MSG_REG_ACK and "注册成功" in m["text"], repr(m))
    # same connection can login
    send_msg(s, MSG_LOGIN, frm="u1", text="pw1")
    m = recv_msg(s)
    check("注册后同连接登录成功", m["type"] == MSG_LOGIN_ACK and "欢迎 u1" in m["text"], repr(m))
    drain(s)
    s.close()

    s, m = register(port, "u1", "xyz")
    check("重复注册被拒绝", m["type"] == MSG_SYSTEM and "已存在" in m["text"], repr(m))
    s.close()

    for bad_name in ("", "a b", "a:b", "a\tb"):
        s, m = register(port, bad_name, "pw")
        ok = m["type"] == MSG_SYSTEM and "注册失败" in m["text"]
        check("非法用户名注册被拒绝(%r)" % bad_name, ok, repr(m))
        s.close()

    for bad_pw in ("", "x" * 64):
        s, m = register(port, "up" + str(len(bad_pw)), bad_pw)
        ok = m["type"] == MSG_SYSTEM and "注册失败" in m["text"]
        check("非法密码注册被拒绝(len=%d)" % len(bad_pw), ok, repr(m))
        s.close()

    # login failures
    s, m = login(port, "nobody", "pw")
    check("未注册账号登录被拒绝", m["type"] == MSG_SYSTEM and "不存在" in m["text"] and is_closed(s), repr(m))
    s.close()

    s, m = login(port, "u1", "wrong")
    check("密码错误登录被拒绝", m["type"] == MSG_SYSTEM and "密码错误" in m["text"] and is_closed(s), repr(m))
    s.close()

    # register u2 and login both
    s2, m = register(port, "u2", "pw2")
    send_msg(s2, MSG_LOGIN, frm="u2", text="pw2")
    m = recv_msg(s2)
    check("第二个账号登录成功", m["type"] == MSG_LOGIN_ACK, repr(m))
    drain(s2)
    s2.close()

    a, m = login(port, "u1", "pw1")
    check("u1 登录成功", m["type"] == MSG_LOGIN_ACK, repr(m))
    b, m = login(port, "u2", "pw2")
    check("u2 登录成功", m["type"] == MSG_LOGIN_ACK, repr(m))
    # a should have received u2 join notice
    msgs_a = drain(a)
    check("上线广播送达已在线用户", any(x["type"] == MSG_SYSTEM and "u2" in x["text"] and "进入聊天室" in x["text"] for x in msgs_a), repr(msgs_a))

    # duplicate login while online
    d, m = login(port, "u1", "pw1")
    # server sends LOGIN_ACK? no: list_find_name finds online -> MSG_SYSTEM "已被占用"
    check("在线同名重复登录被拒绝", m["type"] == MSG_SYSTEM and "已被占用" in m["text"], repr(m))
    d.close()

    # group chat
    send_msg(a, MSG_GROUP, frm="u1", text="你好 世界 hello")
    m = recv_msg(b)
    check("群聊转发为 UTF-8 文本", m["type"] == MSG_GROUP and m["from"] == "u1" and m["text"] == "你好 世界 hello", repr(m))
    check("群聊不回显给发送者", not any(x["type"] == MSG_GROUP for x in drain(a, 0.2)))

    # private chat
    send_msg(a, MSG_PRIVATE, frm="u1", to="u2", text="悄悄话")
    mb = recv_msg(b)
    ma = recv_msg(a)
    check("私聊投递给目标", mb["type"] == MSG_PRIVATE and mb["text"] == "悄悄话" and mb["from"] == "u1", repr(mb))
    check("私聊回显给发送者", ma["type"] == MSG_PRIVATE_ECHO and ma["to"] == "u2" and ma["text"] == "悄悄话", repr(ma))

    # private to offline
    send_msg(a, MSG_PRIVATE, frm="u1", to="ghost", text="hi")
    ma = recv_msg(a)
    check("私聊给离线用户返回系统提示", ma["type"] == MSG_SYSTEM and "ghost" in ma["text"] and "不在线" in ma["text"], repr(ma))

    # private to self
    send_msg(a, MSG_PRIVATE, frm="u1", to="u1", text="自言自语")
    ma = recv_msg(a)
    check("私聊给自己可收到", ma["type"] == MSG_PRIVATE and ma["text"] == "自言自语", repr(ma))

    # list
    send_msg(b, MSG_LIST, frm="u2")
    mb = recv_msg(b)
    check("在线用户列表正确", mb["type"] == MSG_LIST_ACK and "在线用户（2 人）" in mb["text"] and "u1" in mb["text"] and "u2" in mb["text"], repr(mb))

    # --- file upload/download ---
    payload = os.urandom(300 * 1024 + 123)
    stored, ack = upload_raw(a, "u1", "", "data.bin", payload)
    check("大文件分块上传成功", ack is not None and ack["type"] == MSG_FILE_ACK and stored == "data.bin", repr(ack))
    notify = recv_msg(b)
    check("群发文件通知送达其他用户", notify["type"] == MSG_FILE_NOTIFY and "data.bin" in notify["text"], repr(notify))
    got, err = download_raw(b, "u2", stored)
    check("大文件下载内容一致", err is None and got == payload, "err=%r len=%r" % (err, None if got is None else len(got)))

    # duplicate filename -> suffix
    stored2, ack2 = upload_raw(a, "u1", "", "data.bin", b"second-version")
    check("重名上传自动改名（应生成 data_1.bin）", ack2 is not None and ack2["type"] == MSG_FILE_ACK and stored2 == "data_1.bin", repr((stored2, ack2["type"] if ack2 else None)))
    drain(b, 0.4)
    got2, err2 = download_raw(b, "u2", stored2)
    if stored2 == "data_1.bin":
        check("改名后的文件可下载", err2 is None and got2 == b"second-version", repr((got2, err2)))
    else:
        check("重名上传覆盖原文件（缺陷复现）", err2 is None and got2 == b"second-version", repr((got2, err2)))

    # direct file: u1 -> u2
    direct_payload = os.urandom(4096)
    stored3, ack3 = upload_raw(a, "u1", "u2", "dog.png", direct_payload)
    check("定向文件上传成功", ack3 is not None and ack3["type"] == MSG_FILE_ACK and stored3 == "dog.png", repr((stored3, ack3)))
    notify = recv_msg(b)
    check("定向文件仅通知目标用户", notify["type"] == MSG_FILE_NOTIFY and "向你发送了文件 dog.png" in notify["text"], repr(notify))
    got3, err3 = download_raw(b, "u2", "dog.png")
    check("定向文件下载内容一致", err3 is None and got3 == direct_payload, repr(err3))

    # direct file to offline
    send_msg(a, MSG_FILE_META, frm="u1", to="ghost", fname="x.txt", fsize=5)
    m = recv_msg(a)
    check("定向给离线用户上传被拒绝", m["type"] == MSG_FILE_REJECT and "ghost" in m["text"], repr(m))

    # oversize reject
    send_msg(a, MSG_FILE_META, frm="u1", fname="big.bin", fsize=2 * 1024 * 1024 + 1)
    m = recv_msg(a)
    check("超过 max_file_size 被拒绝", m["type"] == MSG_FILE_REJECT and "超过上限" in m["text"], repr(m))

    # zero size reject
    send_msg(a, MSG_FILE_META, frm="u1", fname="zero.bin", fsize=0)
    m = recv_msg(a)
    check("零字节文件上传被拒绝", m["type"] == MSG_FILE_REJECT, repr(m))

    # path traversal upload
    evil_payload = b"EVIL-CONTENT"
    s_tmp, m = login(port, "u2", "pw2")  # duplicate will be rejected; use fresh account instead
    s_tmp.close()
    s3, m = register(port, "u3", "pw3")
    send_msg(s3, MSG_LOGIN, frm="u3", text="pw3")
    recv_msg(s3)
    drain(s3)
    drain(b, 0.4)  # consume u3 join broadcast
    stored4, ack4 = upload_raw(s3, "u3", "", "../../evil.txt", evil_payload)
    check("路径穿越文件名被净化为普通文件名", ack4 is not None and ack4["type"] == MSG_FILE_ACK and stored4 == "evil.txt", repr((stored4, ack4["type"] if ack4 else None)))
    check("上传文件仅保存在 upload_dir 内",
          os.path.isfile(os.path.join(srv.dir, "uploads", "evil.txt"))
          and not os.path.exists(os.path.join(srv.dir, "..", "evil.txt"))
          and not os.path.exists("/evil.txt"))
    drain(b, 0.4)  # consume evil.txt group upload notify

    # traversal download attempt
    send_msg(b, MSG_FILE_GET, frm="u2", fname="../../../../etc/passwd")
    m = recv_msg(b)
    check("路径穿越下载不泄露系统文件", m["type"] == MSG_SYSTEM and "不存在" in m["text"], repr(m))
    send_msg(b, MSG_FILE_GET, frm="u2", fname="..")
    m = recv_msg(b)
    check("下载文件名 '..' 被拒绝", m["type"] == MSG_SYSTEM and "不合法" in m["text"], repr(m))
    send_msg(b, MSG_FILE_GET, frm="u2", fname="missing.txt")
    m = recv_msg(b)
    check("下载不存在文件返回提示", m["type"] == MSG_SYSTEM and "missing.txt" in m["text"], repr(m))

    # interrupted upload cleanup
    before = set(os.listdir(os.path.join(srv.dir, "uploads")))
    send_msg(s3, MSG_FILE_META, frm="u3", fname="broken.bin", fsize=5000)
    ready = recv_msg(s3)
    send_msg(s3, MSG_FILE_DATA, frm="u3", fname="broken.bin", fsize=5000, seq=0, clen=1024, raw_text=b"A" * 1024)
    s3.close()
    time.sleep(0.5)
    after = set(os.listdir(os.path.join(srv.dir, "uploads")))
    check("上传中断后服务器删除未完成文件", "broken.bin" not in after and "broken.bin" in before or "broken.bin" not in after, repr((before, after)))

    # mismatched declared size
    s4, m = register(port, "u4", "pw4")
    send_msg(s4, MSG_LOGIN, frm="u4", text="pw4")
    recv_msg(s4)
    drain(s4)
    drain(b, 0.4)  # consume u4 join broadcast
    stored5, ack5 = upload_raw(s4, "u4", "", "short.bin", b"12345", corrupt_size=100)
    # upload_raw reads one msg after END; server may reject; ensure not ACK
    if ack5 is not None and ack5["type"] == MSG_FILE_ACK:
        check("声明大小与实际不符被拒绝", False, repr(ack5))
    else:
        check("声明大小与实际不符被拒绝", not os.path.exists(os.path.join(srv.dir, "uploads", "short.bin")), repr(ack5))

    # invalid chunk seq
    send_msg(s4, MSG_FILE_META, frm="u4", fname="badseq.bin", fsize=10)
    recv_msg(s4)
    send_msg(s4, MSG_FILE_DATA, frm="u4", fname="badseq.bin", fsize=10, seq=1, clen=10, raw_text=b"0123456789")
    m = recv_msg(s4)
    check("错误分块序号被拒绝并清理", m["type"] == MSG_FILE_REJECT and not os.path.exists(os.path.join(srv.dir, "uploads", "badseq.bin")), repr(m))

    s4.close()

    # quit / logout
    drain(b, 0.5)
    send_msg(a, MSG_LOGOUT, frm="u1")
    m = recv_msg(b)
    check("退出登录广播下线通知", m["type"] == MSG_SYSTEM and "u1" in m["text"] and "离开聊天室" in m["text"], repr(m))
    a.close()
    b.close()
    drain(b, 0.1)


def test_max_clients(port, srv):
    # ensure accounts exist
    for n in ("m1", "m2", "m3"):
        s, _ = register(port, n, "pw")
        s.close()
    clients = []
    ok_count = 0
    for n in ("m1", "m2"):
        s, m = login(port, n, "pw")
        if m["type"] == MSG_LOGIN_ACK:
            ok_count += 1
            clients.append(s)
    check("max_clients=2 时前两个用户登录成功", ok_count == 2)
    s3, m = login(port, "m3", "pw")
    check("超出 max_clients 登录被拒绝", m["type"] == MSG_SYSTEM and "聊天室已满" in m["text"], repr(m))
    s3.close()
    for s in clients:
        s.close()


def test_timeout(port, srv):
    s, _ = register(port, "idle", "pw")
    send_msg(s, MSG_LOGIN, frm="idle", text="pw")
    recv_msg(s)
    t0 = time.time()
    s.settimeout(8)
    closed = False
    try:
        while True:
            d = s.recv(16)
            if d == b"":
                closed = True
                break
    except socket.timeout:
        pass
    except ConnectionResetError:
        closed = True
    elapsed = time.time() - t0
    check("静默连接在 client_timeout 后被心跳线程断开", closed and elapsed < 7.0, "closed=%s elapsed=%.1f" % (closed, elapsed))
    log = srv.log_text()
    check("心跳超时日志记录", "心跳超时并断开" in log)
    s.close()


def test_active_heartbeat(port, srv):
    s, _ = register(port, "alive", "pw")
    send_msg(s, MSG_LOGIN, frm="alive", text="pw")
    recv_msg(s)
    drain(s)
    # server client_timeout=2, scan=1; send heartbeat every 0.8s for 4s
    ok = True
    for _ in range(5):
        time.sleep(0.8)
        try:
            send_msg(s, MSG_HEARTBEAT, frm="alive")
        except OSError:
            ok = False
            break
    time.sleep(1.5)
    try:
        send_msg(s, MSG_GROUP, frm="alive", text="still-here")
    except OSError:
        ok = False
    # check via server log that alive wasn't timed out
    log = srv.log_text()
    check("发送心跳的连接不会被误判超时", ok and "用户 alive 已" not in log, "ok=%s" % ok)
    s.close()


def main():
    # --- main server instance ---
    srv = Server(19101)
    try:
        test_auth_and_chat(srv)
        log = srv.log_text()
        check("聊天日志文件生成并记录了群聊/私聊",
              any(f.startswith("chat-") for f in os.listdir(os.path.join(srv.dir, "logs")))
              and "你好 世界 hello" in open(os.path.join(srv.dir, "logs", os.listdir(os.path.join(srv.dir, "logs"))[0]), encoding="utf-8").read())
        stats = open(os.path.join(srv.dir, "data", "stats.txt"), encoding="utf-8").read()
        check("统计文件 data/stats.txt 已生成", "online=" in stats and "total_msgs=" in stats, stats)
        # sqlite checks
        dbpath = os.path.join(srv.dir, "data", "chat.db")
        out = subprocess.check_output(["sqlite3", dbpath, "SELECT name,salt,hash,length(hash) FROM users WHERE name='u1';"], text=True).strip()
        check("SQLite3 账号库保存盐值与散列且非明文密码", out and "pw1" not in out and len(out.split("|")) == 4, out)
        rows = subprocess.check_output(["sqlite3", dbpath, "SELECT count(*) FROM users;"], text=True).strip()
        check("SQLite3 账号表包含已注册用户", int(rows) >= 4, rows)
    finally:
        srv.cleanup()

    # --- max clients ---
    srv2 = Server(19102, {"max_clients": "2"})
    try:
        test_max_clients(19102, srv2)
    finally:
        srv2.cleanup()

    # --- heartbeat timeout ---
    srv3 = Server(19103, {"client_timeout": "2", "scan_interval": "1"})
    try:
        test_timeout(19103, srv3)
    finally:
        srv3.cleanup()

    # --- active heartbeat keeps alive ---
    srv4 = Server(19104, {"client_timeout": "2", "scan_interval": "1"})
    try:
        test_active_heartbeat(19104, srv4)
    finally:
        srv4.cleanup()

    failed = [r for r in results if not r[1]]
    print("\nSUMMARY total=%d pass=%d fail=%d" % (len(results), len(results) - len(failed), len(failed)))
    for name, ok, detail in failed:
        print("FAILED:", name, detail)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
