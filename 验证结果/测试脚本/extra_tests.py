#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Extra boundary tests: persistence, duplicate-upload safety, queue full, max_file_size boundary."""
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
MSG_LOGIN, MSG_LOGIN_ACK, MSG_GROUP, MSG_SYSTEM, MSG_LIST, MSG_LIST_ACK = 1, 2, 3, 8, 6, 7
MSG_FILE_META, MSG_FILE_READY, MSG_FILE_DATA, MSG_FILE_END, MSG_FILE_ACK = 10, 11, 12, 13, 14
MSG_FILE_REJECT, MSG_FILE_GET, MSG_REG, MSG_REG_ACK, MSG_LOGOUT = 15, 16, 19, 20, 18
results = []


def check(name, cond, detail=""):
    results.append((name, bool(cond), detail))
    print(("[PASS] " if cond else "[FAIL] ") + name + ((" | " + str(detail)) if (detail and not cond) else ""))
    sys.stdout.flush()


def info(msg):
    print("[INFO] " + msg)
    sys.stdout.flush()


def pack(t, frm="", to="", text="", fname="", fsize=0, seq=0, clen=0, raw=None):
    tb = text.encode() if raw is None else raw
    return struct.pack(FMT, t, frm.encode()[:31], to.encode()[:31], tb[:1024], fname.encode()[:127], fsize, seq, clen)


def unpack(d):
    f = struct.unpack(FMT, d)
    return {"type": f[0], "from": f[1].split(b"\0", 1)[0].decode("utf-8", "replace"),
            "to": f[2].split(b"\0", 1)[0].decode("utf-8", "replace"),
            "text_raw": f[3], "text": f[3].split(b"\0", 1)[0].decode("utf-8", "replace"),
            "file_name": f[4].split(b"\0", 1)[0].decode("utf-8", "replace"),
            "file_size": f[5], "chunk_seq": f[6], "chunk_len": f[7]}


def recv_msg(s, timeout=3.0):
    s.settimeout(timeout)
    b = b""
    while len(b) < 1232:
        d = s.recv(1232 - len(b))
        if not d:
            raise EOFError()
        b += d
    return unpack(b)


class Server:
    def __init__(self, port, cwd=None, extra=None):
        self.dir = cwd or tempfile.mkdtemp(prefix="chatextra_")
        self.port = port
        conf = os.path.join(self.dir, "c.conf")
        cfg = dict(port=port, max_clients=16, queue_capacity=64, client_timeout=60, scan_interval=1,
                   upload_dir=os.path.join(self.dir, "uploads"), max_file_size=1048576,
                   log_file=os.path.join(self.dir, "server.log"))
        if extra:
            cfg.update(extra)
        with open(conf, "w") as f:
            for k, v in cfg.items():
                f.write("%s=%s\n" % (k, v))
        self.out_path = os.path.join(self.dir, "out")
        self.base_len = os.path.getsize(self.out_path) if os.path.exists(self.out_path) else 0
        self.out = open(self.out_path, "ab")
        self.proc = subprocess.Popen([BIN, "server", conf], cwd=self.dir, stdin=subprocess.DEVNULL,
                                     stdout=self.out, stderr=subprocess.STDOUT)
        end = time.time() + 5
        while time.time() < end:
            if "聊天服务器已启动" in self.log_since_start():
                time.sleep(0.1)
                return
            time.sleep(0.05)
        raise RuntimeError("server failed")

    def log_since_start(self):
        try:
            with open(self.out_path, "rb") as f:
                f.seek(self.base_len)
                return f.read().decode("utf-8", "replace")
        except OSError:
            return ""

    def log(self):
        try:
            return open(self.out_path, encoding="utf-8", errors="replace").read()
        except OSError:
            return ""

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=8)
            except Exception:
                self.proc.kill()
        self.out.close()


def connect(port):
    return socket.create_connection(("127.0.0.1", port), 3)


def register(port, name, pw):
    s = connect(port)
    s.sendall(pack(MSG_REG, name, text=pw))
    recv_msg(s)
    return s


def drain(s, timeout=0.2):
    while True:
        try:
            recv_msg(s, timeout)
        except Exception:
            return


def login(port, name, pw):
    s = connect(port)
    s.sendall(pack(MSG_LOGIN, name, text=pw))
    m = recv_msg(s, 4)
    if m["type"] == MSG_LOGIN_ACK:
        drain(s, 0.15)
    return s, m


def upload(s, name, fname, payload, target=""):
    s.sendall(pack(MSG_FILE_META, name, target, fname=fname, fsize=len(payload)))
    m = recv_msg(s, 4)
    if m["type"] != MSG_FILE_READY:
        return m
    off, seq = 0, 0
    while off < len(payload):
        chunk = payload[off:off + 1024]
        s.sendall(pack(MSG_FILE_DATA, name, target, fname=fname, fsize=len(payload), seq=seq, clen=len(chunk), raw=chunk))
        seq += 1
        off += len(chunk)
    s.sendall(pack(MSG_FILE_END, name, target, fname=fname, fsize=len(payload), seq=seq))
    return recv_msg(s, 6)


def download(s, name, fname):
    s.sendall(pack(MSG_FILE_GET, name, fname=fname))
    data = bytearray()
    while True:
        m = recv_msg(s, 5)
        if m["type"] == MSG_FILE_DATA:
            data.extend(m["text_raw"][:m["chunk_len"]])
        elif m["type"] == MSG_FILE_END:
            return bytes(data)
        elif m["type"] == MSG_SYSTEM:
            return None


def test_persistence():
    d = tempfile.mkdtemp(prefix="chatpersist_")
    srv = Server(19250, cwd=d)
    try:
        s = register(19250, "persist", "pw123")
        s.sendall(pack(MSG_LOGIN, "persist", text="pw123"))
        recv_msg(s)
        drain(s, 0.15)
        time.sleep(0.2)
        payload = b"PERSIST-DATA" * 100
        ack = upload(s, "persist", "keep.bin", payload)
        check("持久化准备：上传文件成功", ack["type"] == MSG_FILE_ACK)
        s.close()
        time.sleep(0.3)
        srv.stop()

        # new server process on same directory (fresh sqlite connection / channels)
        srv = Server(19250, cwd=d)
        s2, m = login(19250, "persist", "pw123")
        check("服务完全重启后账号仍可登录（SQLite3 持久化）", m["type"] == MSG_LOGIN_ACK, m)
        time.sleep(0.2)
        got = download(s2, "persist", "keep.bin")
        check("服务完全重启后已上传文件仍可下载", got == payload)
        s2.close()
    finally:
        srv.stop()
        shutil.rmtree(d, ignore_errors=True)


def test_duplicate_upload_abort():
    srv = Server(19252)
    try:
        s1 = register(19252, "dup1", "pw")
        s1.sendall(pack(MSG_LOGIN, "dup1", text="pw"))
        recv_msg(s1)
        drain(s1, 0.15)
        time.sleep(0.2)
        ok = upload(s1, "dup1", "same.bin", b"ORIGINAL-CONTENT")
        check("重复上传缺陷复现准备：首次上传成功", ok["type"] == MSG_FILE_ACK)
        path = os.path.join(srv.dir, "uploads", "same.bin")
        check("首次上传文件内容正确", open(path, "rb").read() == b"ORIGINAL-CONTENT")
        # second upload with same filename, abort after META
        s2 = register(19252, "dup2", "pw")
        s2.sendall(pack(MSG_LOGIN, "dup2", text="pw"))
        recv_msg(s2)
        drain(s2, 0.15)
        time.sleep(0.2)
        s2.sendall(pack(MSG_FILE_META, "dup2", fname="same.bin", fsize=100))
        r = recv_msg(s2)
        s2.close()
        time.sleep(0.5)
        exists = os.path.exists(path)
        check("重名上传被中断后原文件仍应保留", exists and open(path, "rb").read() == b"ORIGINAL-CONTENT",
              "exists=%s content=%r" % (exists, open(path, "rb").read()[:20] if exists else None))
        s1.close()
    finally:
        srv.stop()
        shutil.rmtree(srv.dir, ignore_errors=True)


def test_queue_full():
    srv = Server(19253, extra={"queue_capacity": "1", "max_clients": "16"})
    try:
        N = 6
        socks = []
        for i in range(N):
            s = register(19253, "q%d" % i, "pw")
            s.sendall(pack(MSG_LOGIN, "q%d" % i, text="pw"))
            m = recv_msg(s)
            assert m["type"] == MSG_LOGIN_ACK, m
            drain(s, 0.1)
            socks.append(s)
        time.sleep(0.5)

        busy = [0]
        stop = threading.Event()
        recv_counts = [0] * N
        lock = threading.Lock()

        def reader(i):
            s = socks[i]
            s.settimeout(0.3)
            while not stop.is_set():
                try:
                    b = b""
                    while len(b) < 1232:
                        d = s.recv(1232 - len(b))
                        if not d:
                            return
                        b += d
                    m = unpack(b)
                    if m["type"] == MSG_SYSTEM and "服务器繁忙" in m["text"]:
                        with lock:
                            busy[0] += 1
                    elif m["type"] == MSG_GROUP:
                        recv_counts[i] += 1
                except socket.timeout:
                    continue
                except Exception:
                    return

        rts = [threading.Thread(target=reader, args=(i,), daemon=True) for i in range(N)]
        [t.start() for t in rts]

        MSGS = 60

        def sender(i):
            s = socks[i]
            for k in range(MSGS):
                try:
                    s.sendall(pack(MSG_GROUP, "q%d" % i, text="burst-%d-%d" % (i, k)))
                except Exception:
                    break

        st = [threading.Thread(target=sender, args=(i,)) for i in range(N)]
        [t.start() for t in st]
        [t.join() for t in st]
        time.sleep(2.0)

        # verify server still responsive using a fresh connection
        stop.set()
        time.sleep(0.5)
        got_list = False
        try:
            c = register(19253, "qcheck", "pw")
            c.sendall(pack(MSG_LOGIN, "qcheck", text="pw"))
            m = recv_msg(c, 4)
            if m["type"] == MSG_LOGIN_ACK:
                drain(c, 0.15)
                c.sendall(pack(MSG_LIST, "qcheck"))
                for _ in range(5):
                    m = recv_msg(c, 3)
                    if m["type"] == MSG_LIST_ACK:
                        got_list = True
                        break
            c.close()
        except Exception as e:
            info("新连接探活异常: %r" % (e,))
        info("queue_capacity=1 下 6 客户端各连发 60 条群聊：收到“服务器繁忙（队列已满）”提示 %d 次，转发成功消息读数 %s" % (busy[0], recv_counts))
        check("小容量队列压力下服务器保持响应（/list 正常）", got_list, "未收到列表响应")
        check("队列满时触发“服务器繁忙”提示（代码路径实测）", busy[0] > 0, "busy=%d" % busy[0])
        for s in socks:
            try:
                s.close()
            except Exception:
                pass
    finally:
        srv.stop()
        shutil.rmtree(srv.dir, ignore_errors=True)


def test_max_file_boundary():
    srv = Server(19254, extra={"max_file_size": "1024"})
    try:
        s = register(19254, "b1", "pw")
        s.sendall(pack(MSG_LOGIN, "b1", text="pw"))
        recv_msg(s)
        drain(s, 0.15)
        time.sleep(0.2)
        ok = upload(s, "b1", "exact.bin", b"X" * 1024)
        check("文件大小恰好等于 max_file_size 时允许上传", ok["type"] == MSG_FILE_ACK, ok)
        over = upload(s, "b1", "over.bin", b"Y" * 1025)
        check("文件大小超过 max_file_size 1 字节时被拒绝", over["type"] == MSG_FILE_REJECT, over)
        s.close()
    finally:
        srv.stop()
        shutil.rmtree(srv.dir, ignore_errors=True)


def main():
    test_persistence()
    test_duplicate_upload_abort()
    test_queue_full()
    test_max_file_boundary()
    failed = [r for r in results if not r[1]]
    print("\nSUMMARY total=%d pass=%d fail=%d" % (len(results), len(results) - len(failed), len(failed)))
    for n, _, d in failed:
        print("FAILED:", n, d)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
