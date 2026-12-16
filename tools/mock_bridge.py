"""Local mock of the GrowBuddy desktop bridge for bench acceptance.

UDP 8788: answer device hello with a bridge port and token.
HTTP 18787: /state, /reminders, /children, /voice.
"""
import json
import socket
import threading
import time
from datetime import datetime, timedelta
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = 18787
TOKEN = "bench-token"
CHILDREN = [{"id": "c1", "name": "哥哥"}, {"id": "c2", "name": "弟弟"}]
now = datetime.now()
reminder_at = (now + timedelta(minutes=1)).strftime("%H:%M")
STATE = {
    "child": "哥哥",
    "childId": "c1",
    "date": now.strftime("%Y-%m-%d"),
    "serverTime": int(time.time()),
    "money": {"balanceFen": 1250},
    "medals": 3,
    "quote": {"id": "q1", "text": "学而时习之，不亦说乎？", "source": "孔子 · 论语·学而"},
    "weather": {"ok": True, "city": "长沙", "tempC": 18, "text": "多云", "at": int(time.time())},
    "remindersVersion": "r-bench",
}
REMINDERS = {
    "version": "r-bench",
    "items": [
        {"id": "rm1", "time": reminder_at, "text": "休息一下，喝口水", "clip": "break", "voice": True, "enabled": True}
    ],
}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        print("http", fmt % args, flush=True)

    def _json(self, obj, code=200):
        body = json.dumps(obj, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/state":
            self._json(STATE)
        elif path == "/reminders":
            self._json(REMINDERS)
        elif path == "/children":
            self._json({"children": CHILDREN})
        else:
            self.send_error(404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(length)
        if self.path == "/voice":
            self.send_response(204)
            self.end_headers()
        else:
            self.send_error(404)


def udp_loop():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", 8788))
    print("udp 8788 ready", flush=True)
    while True:
        data, addr = sock.recvfrom(4096)
        try:
            msg = json.loads(data)
        except Exception:
            continue
        if msg.get("gb") != "hello":
            continue
        print("hello", msg, addr, flush=True)
        reply = {"gb": "bridge", "port": PORT, "token": TOKEN, "child": "哥哥"}
        sock.sendto(json.dumps(reply).encode(), addr)


threading.Thread(target=udp_loop, daemon=True).start()
print(f"http {PORT} reminder={reminder_at}", flush=True)
ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()