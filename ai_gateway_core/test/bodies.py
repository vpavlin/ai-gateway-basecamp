#!/usr/bin/env python3
"""Local-endpoint clients whose bodies are still on their way (0.2.12 review #6).
Usage: bodies.py PORT TOKEN:COUNT:LENGTH ...  - opens COUNT connections per token, in order, each sending its
headers (Content-Length LENGTH) and 10 bytes of body; 1.5 s later prints the status each got so far ("" = none,
still waiting for its body) as a JSON list of lists, then closes them all."""
import json, socket, sys, time
port = int(sys.argv[1])
groups = []
for spec in sys.argv[2:]:
    tok, count, length = spec.rsplit(":", 2)
    socks = []
    for _ in range(int(count)):
        s = socket.create_connection(("127.0.0.1", port), timeout=5)
        s.sendall(("POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nAuthorization: Bearer %s\r\nContent-Type: application/json\r\n"
                   "Content-Length: %d\r\n\r\n" % (port, tok, int(length))).encode() + b'{"model":"')
        socks.append(s)
        time.sleep(0.02)
    groups.append(socks)
time.sleep(1.5)
out = []
for socks in groups:
    codes = []
    for s in socks:
        s.setblocking(False)
        try:
            d = s.recv(4096)
            line = d.split(b"\r\n", 1)[0].decode("latin-1")
            codes.append(line.split(" ")[1] if line.startswith("HTTP/") else "closed")
        except BlockingIOError:
            codes.append("")
        except OSError:
            codes.append("closed")
    out.append(codes)
print(json.dumps(out))
for socks in groups:
    for s in socks: s.close()
