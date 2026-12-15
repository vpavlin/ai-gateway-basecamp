#!/usr/bin/env python3
"""A local-endpoint client that stays connected (tests of revoked / rotated tokens).
Usage: hold_conn.py PORT TOKEN stream CONTENT MODEL  - a streamed chat; prints {status, done, secs}
       hold_conn.py PORT TOKEN partial CONTENT MODEL - sends the headers and half the body, waits 1.5 s, sends the rest"""
import json, socket, sys, time
port, token, mode, content, model = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5]
body = json.dumps({"model": model, "stream": mode == "stream", "messages": [{"role": "user", "content": content}]}).encode()
head = ("POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nAuthorization: Bearer %s\r\nContent-Type: application/json\r\n"
        "Content-Length: %d\r\n\r\n" % (port, token, len(body))).encode()
t0 = time.time()
s = socket.create_connection(("127.0.0.1", port), timeout=20)
data = b""
try:
    if mode == "partial":
        s.sendall(head + body[: len(body) // 2]); time.sleep(1.5); s.sendall(body[len(body) // 2:])
    else:
        s.sendall(head + body)
    while True:
        b = s.recv(65536)
        if not b: break
        data += b
except OSError:
    pass
line = data.split(b"\r\n", 1)[0].decode("latin-1")
print(json.dumps({"status": line.split(" ")[1] if line.startswith("HTTP/") else "", "done": b"[DONE]" in data, "secs": round(time.time() - t0, 2)}))
