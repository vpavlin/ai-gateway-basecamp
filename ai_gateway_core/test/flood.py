#!/usr/bin/env python3
# AG-R4-L5 (from the reviewer's probe): a local process with no token opens connections in a loop while
# the token holder makes argv[3] requests; prints "ok=N fail=M" for the token holder.
import socket, sys, time, threading
port = int(sys.argv[1]); tok = sys.argv[2]; n = int(sys.argv[3]) if len(sys.argv) > 3 else 30; stop = False
def flood():
    held = []
    while not stop:
        try:
            s = socket.create_connection(("127.0.0.1", port)); held.append(s)
            if len(held) > 200: held.pop(0).close()
        except Exception: time.sleep(0.001)
ths = [threading.Thread(target=flood, daemon=True) for _ in range(4)]
[t.start() for t in ths]; time.sleep(1)
ok = fail = 0
for i in range(n):
    try:
        s = socket.create_connection(("127.0.0.1", port)); s.settimeout(5)
        s.sendall(f"GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nAuthorization: Bearer {tok}\r\n\r\n".encode())
        d = b""
        while True:
            x = s.recv(65536)
            if not x: break
            d += x
        if d.startswith(b"HTTP/1.1 200"): ok += 1
        else: fail += 1
        s.close()
    except Exception: fail += 1
stop = True
print(f"ok={ok} fail={fail}")
