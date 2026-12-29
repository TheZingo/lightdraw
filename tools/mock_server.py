#!/usr/bin/env python3
"""Local stand-in for the LightDraw board, to test html/interface.html without hardware.

Serves the interface and the same endpoints as the firmware (/, /favicon.ico,
/status, /settings, POST /led and the /ws WebSocket) and prints every LED change.
Uses only the Python standard library.

    python tools/mock_server.py            # then open http://localhost:8080
    python tools/mock_server.py --port 9000 --leds 50
"""

import argparse
import base64
import hashlib
import json
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs

ROOT = Path(__file__).resolve().parent.parent
WS_MAGIC = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
START = time.time()

leds = []
color = {"gamma": 2.2, "red": 255, "green": 176, "blue": 240, "brightness": 255, "maxMilliamps": 250}
layout = ""  # LED positions saved by "Map LEDs" (JSON text), kept in memory like the board's flash
palette = ""  # the page's color palette (JSON text)
leds_lock = threading.Lock()
ws_clients = set()  # open WebSocket connections (Handler instances), to forward changes like the board
ws_clients_lock = threading.Lock()
num_leds = 50


def set_led(params):
    """Apply an id/r/g/b command like the firmware does; returns an error text or None."""
    try:
        led_id = int(params["id"])
        rgb = [int(params[c]) for c in ("r", "g", "b")]
    except (KeyError, ValueError):
        return "malformed message, expected id=..&r=..&g=..&b=.."
    if not 0 <= led_id < num_leds:
        return f"LED index {led_id} out of range"
    with leds_lock:
        leds[led_id] = [max(0, min(255, v)) for v in rgb]
    print(f"LED {led_id:2d} -> rgb{tuple(leds[led_id])}")
    return None


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass  # keep the console for LED changes

    def send_body(self, code, content_type, body):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/ws" and self.headers.get("Upgrade", "").lower() == "websocket":
            return self.websocket()
        if self.path == "/":
            # read on every request, so edits to the page show up after a reload
            return self.send_body(200, "text/html", (ROOT / "html" / "interface.html").read_bytes())
        if self.path == "/favicon.ico":
            return self.send_body(200, "image/x-icon", (ROOT / "html" / "favicon.ico").read_bytes())
        if self.path == "/status":
            with leds_lock:
                data = [{"id": i, "r": c[0], "g": c[1], "b": c[2]} for i, c in enumerate(leds)]
            return self.send_body(200, "application/json", json.dumps({"data": data}))
        if self.path == "/color":
            return self.send_body(200, "application/json", json.dumps(dict(color, leds=num_leds)))
        if self.path == "/layout":
            if not layout:
                return self.send_body(404, "text/plain", "no layout saved")
            return self.send_body(200, "application/json", layout)
        if self.path == "/palette":
            if not palette:
                return self.send_body(404, "text/plain", "no palette saved")
            return self.send_body(200, "application/json", palette)
        if self.path == "/settings":
            return self.send_body(200, "application/json", json.dumps({
                "chip id": "mock", "ssid": "mock-wifi", "ip": self.server.server_address[0],
                "mac": "00:00:00:00:00:00", "uptime": str(int((time.time() - START) * 1000)),
                "leds": str(num_leds), "data pin": "12"}))
        self.send_body(404, "text/plain", "not found")

    def do_POST(self):
        global layout, palette
        length = int(self.headers.get("Content-Length", 0))
        form = {k: v[0] for k, v in parse_qs(self.rfile.read(length).decode(), keep_blank_values=True).items()}
        if self.path == "/color":
            for key in color:
                if key in form:
                    color[key] = float(form[key]) if key == "gamma" else int(form[key])
            print(("color saved: " if form.get("save") == "1" else "color preview: ") + json.dumps(color))
            return self.send_body(200, "text/plain", "OK")
        if self.path == "/layout":
            if "layout" not in form:
                return self.send_body(400, "text/plain", "set layout parameter")
            layout = form["layout"]
            print(f"layout saved: {layout}" if layout else "layout reset to default")
            return self.send_body(200, "text/plain", "OK")
        if self.path == "/palette":
            if "palette" not in form:
                return self.send_body(400, "text/plain", "set palette parameter")
            if len(form["palette"]) > 200 or any(c not in '[]",# 0123456789abcdefABCDEF' for c in form["palette"]):
                return self.send_body(400, "text/plain", "invalid palette")
            palette = form["palette"]
            print(f"palette saved: {palette}" if palette else "palette reset to default")
            return self.send_body(200, "text/plain", "OK")
        if self.path != "/led":
            return self.send_body(404, "text/plain", "not found")
        params = {"id": form.get("id"), "r": form.get("red"), "g": form.get("green"), "b": form.get("blue")}
        error = set_led({k: v for k, v in params.items() if v is not None})
        if not error:
            with leds_lock:
                r, g, b = leds[int(params["id"])]
            self.broadcast(f"id={params['id']}&r={r}&g={g}&b={b}")
        self.send_body(500 if error else 200, "text/plain", error or "OK")

    # --- minimal WebSocket server (RFC 6455), enough for the interface ---

    def websocket(self):
        key = self.headers["Sec-WebSocket-Key"]
        accept = base64.b64encode(hashlib.sha1((key + WS_MAGIC).encode()).digest()).decode()
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        self.close_connection = True
        self.send_lock = threading.Lock()
        with ws_clients_lock:
            ws_clients.add(self)
        print("ws connect")
        try:
            while True:
                opcode, payload = self.read_frame()
                if opcode == 0x1:  # text
                    msg = payload.decode(errors="replace")
                    # one message may carry several commands separated by ';'
                    commands = [c for c in msg.split(";") if c]
                    if len(commands) > 1:
                        print(f"ws: batch of {len(commands)} commands")
                    ok = True
                    for command in commands:
                        params = {k: v[0] for k, v in parse_qs(command).items()}
                        error = set_led(params)
                        if error:
                            ok = False
                            print(f"ws: {error}: {command!r}")
                    if ok:
                        self.broadcast(msg)
                elif opcode == 0x9:  # ping
                    self.write_frame(0xA, payload)
                elif opcode == 0x8:  # close
                    self.write_frame(0x8, payload[:2])
                    break
                else:
                    print(f"ws: ignored frame with opcode {opcode} ({len(payload)} bytes)")
        except (ConnectionError, OSError):
            pass
        with ws_clients_lock:
            ws_clients.discard(self)
        print("ws disconnect")

    def broadcast(self, msg):
        """Forward a change to the other open pages (not back to the sender), like the firmware."""
        with ws_clients_lock:
            others = [c for c in ws_clients if c is not self]
        for other in others:
            try:
                other.write_frame(0x1, msg.encode())
            except OSError:
                pass

    def read_exact(self, n):
        data = self.rfile.read(n)
        if len(data) < n:
            raise ConnectionError("connection closed")
        return data

    def read_frame(self):
        b0, b1 = self.read_exact(2)
        length = b1 & 0x7F
        if length == 126:
            length = struct.unpack(">H", self.read_exact(2))[0]
        elif length == 127:
            length = struct.unpack(">Q", self.read_exact(8))[0]
        mask = self.read_exact(4) if b1 & 0x80 else b"\0\0\0\0"
        payload = bytes(c ^ mask[i % 4] for i, c in enumerate(self.read_exact(length)))
        return b0 & 0x0F, payload

    def write_frame(self, opcode, payload=b""):
        with self.send_lock:
            self._write_frame(opcode, payload)

    def _write_frame(self, opcode, payload):
        header = bytes([0x80 | opcode])
        if len(payload) < 126:
            header += bytes([len(payload)])
        else:
            header += bytes([126]) + struct.pack(">H", len(payload))
        self.wfile.write(header + payload)
        self.wfile.flush()


class Server(ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        # browsers drop idle keep-alive connections; that is not worth a traceback
        import sys
        if isinstance(sys.exc_info()[1], ConnectionError):
            return
        super().handle_error(request, client_address)


def main():
    global num_leds, leds
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--host", default="127.0.0.1", help="use 0.0.0.0 to test from a phone on the same network")
    parser.add_argument("--leds", type=int, default=50, help="number of LEDs (NUM_LEDS in main.cpp)")
    args = parser.parse_args()
    num_leds = args.leds
    leds = [[0, 0, 0] for _ in range(num_leds)]
    server = Server((args.host, args.port), Handler)
    print(f"LightDraw mock running on http://{'localhost' if args.host == '127.0.0.1' else args.host}:{args.port}  (Ctrl+C to stop)")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
