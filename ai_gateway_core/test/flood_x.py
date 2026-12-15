#!/usr/bin/env python3
# modes: silent | byte | slowhdr | badtok ; argv: port tok n mode threads userDelayMs
import socket, sys, time, threading
port=int(sys.argv[1]); tok=sys.argv[2]; n=int(sys.argv[3]); mode=sys.argv[4]; nth=int(sys.argv[5]); ud=float(sys.argv[6])/1000; stop=False
cnt=[0]
def flood():
    held=[]
    while not stop:
        try:
            s=socket.create_connection(("127.0.0.1",port)); cnt[0]+=1
            if mode=="byte": s.sendall(b"G")
            elif mode=="slowhdr": s.sendall(f"POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nX-A: ".encode())
            elif mode=="badtok": s.sendall(f"POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nAuthorization: Bearer aigw-{'0'*40}\r\nContent-Length: 10\r\n\r\n".encode())
            held.append(s)
            if len(held)>200: held.pop(0).close()
        except Exception: time.sleep(0.001)
ths=[threading.Thread(target=flood,daemon=True) for _ in range(nth)]
[t.start() for t in ths]; time.sleep(1)
ok=fail=0; errs={}
for i in range(n):
    try:
        s=socket.create_connection(("127.0.0.1",port)); s.settimeout(5)
        if ud: time.sleep(ud)
        s.sendall(f"GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nAuthorization: Bearer {tok}\r\n\r\n".encode())
        d=b""
        while True:
            x=s.recv(65536)
            if not x: break
            d+=x
        if d.startswith(b"HTTP/1.1 200"): ok+=1
        else: fail+=1; k="empty" if not d else d[:12].decode(); errs[k]=errs.get(k,0)+1
        s.close()
    except Exception as e: fail+=1; errs[type(e).__name__]=errs.get(type(e).__name__,0)+1
stop=True
print(f"{mode} th={nth} delay={ud*1000:.0f}ms ok={ok} fail={fail} {errs} floodconns={cnt[0]}")
