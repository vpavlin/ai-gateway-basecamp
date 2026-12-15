#!/usr/bin/env python3
# Open N connections to the local endpoint, send nothing (or a partial header), hold them.
import socket, sys, time
port, n, hold = int(sys.argv[1]), int(sys.argv[2]), float(sys.argv[3])
socks = []
for i in range(n):
    s = socket.create_connection(("127.0.0.1", port)); s.send(b"POST /v1/chat/completions HTTP/1.1\r\n"); socks.append(s)
print("opened", len(socks), flush=True)
time.sleep(hold)
