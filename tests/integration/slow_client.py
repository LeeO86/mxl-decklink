#!/usr/bin/env python3
"""Slow and silent clients must not stall the web server.

    slow_client.py <port> [seconds] [big-path]

Opens one connection that sends nothing, and one that asks for a big reply (or opens a WebSocket)
with a tiny receive buffer and never reads it. Meanwhile /livez and /metrics must answer within
100 ms every time, for `seconds` (default 30). Exit 0 on pass, 1 on the first slow answer.
"""
import socket
import sys
import time

port = int(sys.argv[1])
seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 30.0
big_path = sys.argv[3] if len(sys.argv) > 3 else "/"
LIMIT = 0.1

# 1. connects and sends nothing
silent = socket.create_connection(("127.0.0.1", port))
# 2. asks for a reply (or a WebSocket) and never reads it, with a tiny receive buffer
stuck = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
stuck.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
stuck.connect(("127.0.0.1", port))
stuck.sendall((f"GET {big_path} HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())


def get(path):
    start = time.monotonic()
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
            s.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
            head = s.recv(64)
            while s.recv(65536):
                pass
        ok = head.startswith(b"HTTP/1.1 ")
    except OSError:
        ok = False
    return ok, time.monotonic() - start


end = time.monotonic() + seconds
n = 0
worst = 0.0
while time.monotonic() < end:
    for path in ("/livez", "/metrics"):
        ok, took = get(path)
        n += 1
        worst = max(worst, took)
        if not ok or took > LIMIT:
            print(f"FAIL {path} after {n} requests: ok={ok} took {took * 1000:.0f} ms (limit {LIMIT * 1000:.0f} ms)")
            sys.exit(1)
    time.sleep(0.05)
print(f"ok {n} requests in {seconds:.0f} s with a silent and a non-reading client, slowest {worst * 1000:.1f} ms")
silent.close()
stuck.close()
