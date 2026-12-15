#!/usr/bin/env python3
# Round-4 fake provider (from the reviewer's capture probe): logs each POST body (one JSON per line) to
# argv[2]. Tools -> a tool-call answer (finish_reason tool_calls); legacy functions -> a function_call
# answer; otherwise the answer is cut by its limit (finish_reason "length"), streamed or whole. Model
# "m400" refuses with an error that is not about stream_options. GET /api/tags answers 200 with no
# "models" list (not an Ollama).
import json, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
PORT = int(sys.argv[1]); LOG = sys.argv[2]
class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    def log_message(self, *a): pass
    def reply(self, code, obj):
        b = json.dumps(obj).encode()
        self.send_response(code); self.send_header("Content-Type", "application/json"); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def do_GET(self):
        return self.reply(200, {"object": "list", "data": [{"id": "m1", "object": "model"}, {"id": "m400", "object": "model"}]})
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0")); req = json.loads(self.rfile.read(n) or b"{}")
        with open(LOG, "a") as f: f.write(json.dumps(req) + "\n")
        if req.get("model") == "m400":
            return self.reply(400, {"error": {"message": "max_tokens is not supported with this model; use max_completion_tokens"}})
        if req.get("tools"):
            msg = {"role": "assistant", "content": None, "tool_calls": [{"id": "c1", "type": "function", "function": {"name": "f", "arguments": "{}"}}]}
            return self.reply(200, {"id": "x", "object": "chat.completion", "choices": [{"index": 0, "message": msg, "finish_reason": "tool_calls"}]})
        if req.get("functions"):
            msg = {"role": "assistant", "content": None, "function_call": {"name": "f", "arguments": "{}"}}
            return self.reply(200, {"id": "x", "object": "chat.completion", "choices": [{"index": 0, "message": msg, "finish_reason": "function_call"}]})
        if req.get("stream"):
            self.send_response(200); self.send_header("Content-Type", "text/event-stream"); self.end_headers()
            for t in ["he", "llo"]:
                self.wfile.write(("data: " + json.dumps({"choices": [{"index": 0, "delta": {"content": t}, "finish_reason": None}]}) + "\n\n").encode()); self.wfile.flush()
            self.wfile.write(("data: " + json.dumps({"choices": [{"index": 0, "delta": {}, "finish_reason": "length"}]}) + "\n\ndata: [DONE]\n\n").encode()); return
        return self.reply(200, {"id": "x", "object": "chat.completion", "choices": [{"index": 0, "message": {"role": "assistant", "content": "hi"}, "finish_reason": "length"}]})
ThreadingHTTPServer(("127.0.0.1", PORT), H).serve_forever()
