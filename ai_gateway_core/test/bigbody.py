#!/usr/bin/env python3
# Unauthenticated, wrong Host: announce 4 MB and send it slowly. When does the server say 403?
import socket, sys, time
port = int(sys.argv[1])
s = socket.create_connection(("127.0.0.1", port)); s.settimeout(0.5)
s.send(b"POST /v1/chat/completions HTTP/1.1\r\nHost: evil.example\r\nContent-Length: 4000000\r\n\r\n")
t0 = time.time(); got = b""
try: got = s.recv(200)
except socket.timeout: pass
print("after headers only, %.1fs: %r" % (time.time() - t0, got[:40]), flush=True)
try:
    s.sendall(b"x" * 4000000)
except OSError as e:
    print("after full unauthenticated body: closed (%s)" % e.__class__.__name__, flush=True); sys.exit(0)
s.settimeout(5)
try: got = s.recv(200)
except socket.timeout: got = b"(timeout)"
print("after full unauthenticated body: %r" % got[:40], flush=True)
