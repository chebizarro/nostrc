#!/usr/bin/env python3
"""HTTP refusal followed by a real reconnect upgrade; no timing-based replies."""
import base64
import hashlib
import json
import socketserver
import struct
import subprocess
import sys
import threading


class Relay(socketserver.StreamRequestHandler):
    def frame(self, value):
        payload = json.dumps(value).encode()
        header = bytes([0x81, len(payload)]) if len(payload) < 126 else b"\x81\x7e" + struct.pack("!H", len(payload))
        self.wfile.write(header + payload)
        self.wfile.flush()

    def handle(self):
        request = self.rfile.readline().split()
        if len(request) < 2:
            return
        headers = {}
        while line := self.rfile.readline().strip():
            key, value = line.decode().split(":", 1)
            headers[key.lower()] = value.strip()
        with self.server.lock:
            attempt = self.server.attempts.get(request[1], 0) + 1
            self.server.attempts[request[1]] = attempt
        try:
            if request[1] == b"/unavailable" or attempt == 2:
                # Keep the HTTP transport open: HTTP establishment must not
                # become WS success even before the peer closes it.
                self.wfile.write(b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 100\r\nConnection: keep-alive\r\n\r\n")
                self.wfile.flush()
                assert self.rfile.read(1) == b"", "client wrote a REQ before a WebSocket upgrade"
                return
            key = headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
            accept = base64.b64encode(hashlib.sha1(key.encode()).digest()).decode()
            self.wfile.write(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n\r\n").encode())
            self.wfile.flush()
            while header := self.rfile.read(2):
                if len(header) != 2 or header[0] & 15 == 8:
                    return
                length = header[1] & 127
                if length == 126:
                    length = struct.unpack("!H", self.rfile.read(2))[0]
                elif length == 127:
                    length = struct.unpack("!Q", self.rfile.read(8))[0]
                mask = self.rfile.read(4)
                payload = self.rfile.read(length)
                message = json.loads(bytes(c ^ mask[i % 4] for i, c in enumerate(payload)))
                if message[0] == "EVENT" and request[1] == b"/publish-drop":
                    return  # Transport loss, deliberately no OK false.
                if request[1].startswith(b"/diag-"):
                    with self.server.lock:
                        if message[0] == "EVENT":
                            assert request[1] in (b"/diag-ok", b"/diag-auth", b"/diag-silent", b"/diag-signer")
                            event = message[1]
                            assert event["kind"] == 24133
                            if request[1] != b"/diag-silent":
                                denied = request[1] == b"/diag-auth"
                                self.frame(["OK", event["id"], not denied,
                                            "auth-required: fixture requires AUTH" if denied else ""])
                            if request[1] == b"/diag-signer":
                                self.server.events.append(event)
                                for peer, sid, recipient in self.server.subscriptions:
                                    if ["p", recipient] in event["tags"]:
                                        try:
                                            peer.frame(["EVENT", sid, event])
                                        except OSError:
                                            pass
                        elif message[0] == "REQ":
                            sid, f = message[1:3]
                            if request[1] == b"/diag-signer":
                                recipient = f["#p"][0]
                                self.server.subscriptions.append((self, sid, recipient))
                                for event in self.server.events:
                                    if ["p", recipient] in event["tags"]:
                                        self.frame(["EVENT", sid, event])
                            self.frame(["EOSE", sid])
                    continue
                if message[0] == "REQ":
                    response = json.dumps(["EOSE", message[1]]).encode()
                    self.wfile.write(bytes([0x81, len(response)]) + response)
                    self.wfile.flush()
                    if attempt == 1:
                        return
        except (BrokenPipeError, ConnectionResetError):
            pass


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        self.errors.append(sys.exc_info()[1])


class NotTLS(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(3)
        try:
            if self.request.recv(1):
                self.request.sendall(b"HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n")
        except OSError:
            pass


with Server(("127.0.0.1", 0), Relay) as server, Server(("127.0.0.1", 0), NotTLS) as tls:
    server.lock = threading.Lock()
    server.attempts = {}
    server.subscriptions = []
    server.events = []
    server.errors = []
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    args = [sys.argv[1], f"ws://127.0.0.1:{server.server_address[1]}"]
    tls_thread = None
    if sys.argv[2:] == ["--nip46"]:
        tls_thread = threading.Thread(target=tls.serve_forever, daemon=True)
        tls_thread.start()
        args.append(f"wss://127.0.0.1:{tls.server_address[1]}")
    try:
        result = subprocess.run(args, timeout=35)
    finally:
        if tls_thread:
            tls.shutdown()
            tls_thread.join()
        server.shutdown()
        thread.join()
    assert not server.errors, server.errors
    if result.returncode == 0 and sys.argv[2:] != ["--nip46"]:
        assert server.attempts.get(b"/reconnect", 0) == 3, server.attempts
    sys.exit(result.returncode)
