#!/usr/bin/env python3
"""验证“未检查的 double -> 整型转换”是否已被修复。

用法（在 software/tests 下）：
    python crash_repro.py --exe build/san/app_float_trap.exe
    python crash_repro.py --exe build/san/app_float_trap.exe --case role
    python crash_repro.py --exe ../build/app.exe --case conv

修复前用 --expect crash：float-cast-overflow 陷阱构建会把越界转换编译成 ud2，
进程收到 Illegal instruction（Windows 退出码 132）。
修复后默认 --expect alive：非法数值返回 code=1，服务保持运行。
"""

import argparse
import os
import socket
import subprocess
import sys
import time

CASES = {
    # name: (method, path, body, need_login)
    "conv": ("GET", "/api/messages?conversationId=1e300", None, False),
    "ticket": ("GET", "/api/moderation/conversation?ticketId=1e300", None, False),
    "role": ("POST", "/api/dev/account",
             '{"username":"crashuser","password":"passw0rd","role":1e300}', True),
    "score": ("POST", "/api/ratings", '{"orderId":1,"score":1e300}', True),
}


def exchange(port, raw, timeout=2.0):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout)
        s.sendall(raw)
        s.settimeout(timeout)
        data = b""
        try:
            while True:
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
        except socket.timeout:
            pass
        s.close()
        return data
    except OSError:
        return b""


def wait_port(port, proc, attempts=100):
    for _ in range(attempts):
        if proc.poll() is not None:
            return False
        try:
            s = socket.create_connection(("127.0.0.1", port), 0.2)
            s.close()
            return True
        except OSError:
            time.sleep(0.1)
    return False


def http_request(method, path, body=None, cookie=None):
    headers = "Host: 127.0.0.1\r\n"
    if cookie:
        headers += "Cookie: " + cookie + "\r\n"
    if body is not None:
        headers += "Content-Type: application/json\r\n"
        headers += "Content-Length: " + str(len(body.encode())) + "\r\n"
    raw = method + " " + path + " HTTP/1.1\r\n" + headers + "\r\n"
    if body is not None:
        raw += body
    return raw.encode()


def login(port):
    resp = exchange(port, http_request(
        "POST", "/api/login", '{"username":"admin","password":"admin1234"}'))
    for line in resp.split(b"\r\n"):
        if line.lower().startswith(b"set-cookie:"):
            return line.split(b":", 1)[1].strip().split(b";", 1)[0].decode()
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True, help="被测 app.exe")
    parser.add_argument("--case", choices=sorted(CASES), default="conv")
    parser.add_argument("--port", type=int, default=8095)
    parser.add_argument("--expect", choices=["crash", "alive"], default="alive")
    args = parser.parse_args()

    method, path, body, need_login = CASES[args.case]
    exe = os.path.abspath(args.exe)
    if not os.path.exists(exe):
        print("executable not found:", exe)
        return 2
    proc = subprocess.Popen([exe, str(args.port)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        if not wait_port(args.port, proc):
            print("server failed to start, exit_code=", proc.poll())
            return 2

        cookie = login(args.port) if need_login else None
        print("case: %s\nrequest: %s %s%s" % (
            args.case, method, path, (" body=" + body) if body else ""))
        resp = exchange(args.port, http_request(method, path, body, cookie))
        deadline = time.time() + 3.0
        while time.time() < deadline and proc.poll() is None:
            time.sleep(0.1)
        code = proc.poll()
        if code is None:
            print("result: server alive")
            print("response:", resp.decode(errors="replace").split("\r\n\r\n")[-1][:300])
            ok = args.expect == "alive"
        else:
            print("result: server CRASHED, exit_code=%s" % code)
            ok = args.expect == "crash"
        print("expectation:", args.expect, "->", "PASS" if ok else "FAIL")
        return 0 if ok else 1
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
