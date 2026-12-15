#!/usr/bin/env python3
# Ollama-shaped fake for the round-3 tests: /v1/models lists a local model, two Ollama *cloud* models and
# one more model that only /api/tags says runs elsewhere (remote_host). Chat logs the body it got (one
# line each) and answers; the model "leak" fails with an error that repeats the Authorization header.
import json, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
PORT = int(sys.argv[1]); LOG = sys.argv[2]
MODELS = ["llama3.2:latest", "gpt-oss:120b-cloud", "glm-4.6:cloud", "borrowed:latest", "leak"]
class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def reply(self, code, obj):
        b = json.dumps(obj).encode()
        self.send_response(code); self.send_header("Content-Type", "application/json"); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def do_GET(self):
        if self.path.rstrip("/").endswith("/api/tags"):
            tags = [{"name": m, "model": m} for m in MODELS]
            for t in tags:
                if t["name"] in ("borrowed:latest", "gpt-oss:120b-cloud", "glm-4.6:cloud"): t["remote_host"] = "https://ollama.com:443"
            return self.reply(200, {"models": tags})
        return self.reply(200, {"object": "list", "data": [{"id": m, "object": "model", "owned_by": "library"} for m in MODELS]})
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0")); body = self.rfile.read(n)
        with open(LOG, "ab") as f: f.write(body + b"\n")
        try: req = json.loads(body)
        except Exception: req = {}
        if req.get("model") == "leak":
            return self.reply(500, {"error": {"message": "refused " + (self.headers.get("Authorization") or "") + " " + "x" * 2000}})
        if req.get("stream"):
            self.send_response(200); self.send_header("Content-Type", "text/event-stream"); self.end_headers()
            self.wfile.write(b'data: {"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n')
            return
        return self.reply(200, {"id": "x", "object": "chat.completion", "choices": [{"index": 0, "message": {"role": "assistant", "content": "ok"}, "finish_reason": "stop"}]})
ThreadingHTTPServer(("127.0.0.1", PORT), H).serve_forever()
