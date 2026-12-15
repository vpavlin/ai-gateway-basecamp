#!/usr/bin/env python3
# The local endpoint under a connection flood: first HOLD more connections than it has slots (opened one
# after another, so every slot really fills and the eviction path runs), then keep flooding from threads
# while the token holder sends its requests (0.2.10 review #3, after the reviewer's hold.py).
# modes: silent | byte | slowhdr | badtok ; argv: port tok n mode threads userDelayMs [held=300]
import socket, sys, time, threading
port=int(sys.argv[1]); tok=sys.argv[2]; n=int(sys.argv[3]); mode=sys.argv[4]; nth=int(sys.argv[5]); ud=float(sys.argv[6])/1000
nheld=int(sys.argv[7]) if len(sys.argv)>7 else 300
stop=False
cnt=[0]
def opener():
    s=socket.create_connection(("127.0.0.1",port)); cnt[0]+=1
    if mode=="byte": s.sendall(b"G")
    elif mode=="slowhdr": s.sendall(f"POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nX-A: ".encode())
    elif mode=="badtok": s.sendall(f"POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nAuthorization: Bearer aigw-{'0'*40}\r\nContent-Length: 10\r\n\r\n".encode())
    return s
# phase 1: more held connections than the endpoint has slots (256), opened sequentially
held=[]
for i in range(nheld):
    try: held.append(opener())
    except Exception: time.sleep(0.005)
time.sleep(0.5)
# phase 2: threads keep opening more while the token holder asks
def flood():
    mine=[]
    while not stop:
        try:
            mine.append(opener())
            if len(mine)>200: mine.pop(0).close()
        except Exception: time.sleep(0.001)
ths=[threading.Thread(target=flood,daemon=True) for _ in range(nth)]
[t.start() for t in ths]; time.sleep(0.5)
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
for s in held:
    try: s.close()
    except Exception: pass
print(f"{mode} held={nheld} th={nth} delay={ud*1000:.0f}ms ok={ok} fail={fail} {errs} floodconns={cnt[0]}")
