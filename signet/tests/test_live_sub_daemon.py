#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""One signetd keeps consuming live NIP-46 requests after EOSE (nostrc-c8rjw).

A loopback relay that applies `since` to live events as well as stored ones,
pings like Khatru and enforces a read deadline. The stored backlog holds a
request from a client whose clock runs ahead. Across two disconnects, an idle
gap of several ping cycles, a half-open connection and a relay-side CLOSED,
every request must get exactly one reply from the same process, with no signal
sent to it, and /ready must be false while the live subscription is lost.
"""
import base64
import collections
import hashlib
import json
import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

BUNKER_SECRET = '01' * 32
PING_SECONDS, READ_DEADLINE = 0.5, 3.0


class Connection:
    """One websocket peer: frames in on a reader thread, pings on a timer."""

    def __init__(self, relay, sock):
        self.relay, self.sock = relay, sock
        self.lock = threading.Lock()
        self.subs = {}
        self.pongs = 0
        self.black_hole = False  # half-open: bytes vanish, the socket stays open

    def frame(self, opcode, data):
        header = bytes([0x80 | opcode])
        header += bytes([len(data)]) if len(data) < 126 else b'\x7e' + struct.pack('!H', len(data))
        with self.lock:
            if not self.black_hole:
                self.sock.sendall(header + data)

    def send(self, obj):
        self.frame(1, json.dumps(obj, separators=(',', ':')).encode())

    def exact(self, n):
        data = b''
        while len(data) < n:
            chunk = self.sock.recv(n - len(data))
            if not chunk:
                raise EOFError()
            data += chunk
        return data

    def close(self):
        self.relay.closed(self)  # no later publish may pick this socket
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()

    def pinger(self):
        try:
            while not self.relay.closing.wait(PING_SECONDS):
                self.frame(9, b'')
        except OSError:
            pass

    def run(self):
        try:
            head = b''
            while not head.endswith(b'\r\n\r\n'):
                head += self.exact(1)
            if b'sec-websocket-key:' not in head.lower():
                body = b'{"name":"live-sub-fixture","supported_nips":[1,11]}'
                self.sock.sendall(b'HTTP/1.1 200 OK\r\nContent-Type: application/nostr+json\r\n'
                                  b'Connection: close\r\nContent-Length: %d\r\n\r\n' % len(body) + body)
                return
            key = next(line.split(b':', 1)[1].strip() for line in head.split(b'\r\n')
                       if line.lower().startswith(b'sec-websocket-key:'))
            accept = base64.b64encode(hashlib.sha1(
                key + b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest())
            self.sock.sendall(b'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n'
                              b'Connection: Upgrade\r\nSec-WebSocket-Accept: ' + accept + b'\r\n\r\n')
            self.relay.opened(self)
            threading.Thread(target=self.pinger, daemon=True).start()
            self.sock.settimeout(READ_DEADLINE)
            while True:
                first, second = self.exact(2)
                size = second & 127
                if size == 126:
                    size = struct.unpack('!H', self.exact(2))[0]
                mask = self.exact(4) if second & 128 else b'\0' * 4
                data = bytes(v ^ mask[i % 4] for i, v in enumerate(self.exact(size)))
                if self.black_hole:
                    continue
                opcode = first & 15
                if opcode == 8:
                    break
                if opcode == 9:
                    self.frame(10, data)
                elif opcode == 10:
                    self.pongs += 1
                elif opcode == 1:
                    self.relay.handle(self, json.loads(data))
        except (EOFError, OSError):
            pass
        finally:
            if not self.black_hole:
                self.close()
            self.relay.closed(self)


class Relay:
    def __init__(self, on_reply):
        self.on_reply = on_reply
        self.closing = threading.Event()
        self.lock = threading.RLock()
        self.stored, self.connections, self.sinces = [], [], []
        self.listener = socket.create_server(('127.0.0.1', 0))
        self.url = 'ws://127.0.0.1:%d' % self.listener.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                sock, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=Connection(self, sock).run, daemon=True).start()

    def opened(self, connection):
        with self.lock:
            self.connections.append(connection)

    def closed(self, connection):
        with self.lock:
            if connection in self.connections and not connection.black_hole:
                self.connections.remove(connection)

    @staticmethod
    def matches(filt, event):
        return (event['kind'] in filt['kinds'] and event['created_at'] >= filt.get('since', 0) and
                any(t[0] == 'p' and t[1] in filt['#p'] for t in event['tags']))

    def handle(self, connection, frame):
        with self.lock:
            if frame[0] == 'REQ':
                sid, filt = frame[1:3]
                for event in sorted(self.stored, key=lambda e: -e['created_at']):
                    if self.matches(filt, event):
                        connection.send(['EVENT', sid, event])
                connection.subs[sid] = filt
                self.sinces.append(filt['since'])
                connection.send(['EOSE', sid])
            elif frame[0] == 'CLOSE':
                connection.subs.pop(frame[1], None)
            elif frame[0] == 'EVENT':
                connection.send(['OK', frame[1]['id'], True, ''])
                self.on_reply(frame[1])

    def publish(self, event):
        """Store, then fan out to live subscriptions, as a relay does."""
        with self.lock:
            self.stored.append(event)
            for connection in list(self.connections):
                for sid, filt in connection.subs.items():
                    if self.matches(filt, event):
                        try:
                            connection.send(['EVENT', sid, event])
                        except OSError:
                            break  # peer gone: its next REQ gets the stored copy

    def refuse(self, connection):
        with self.lock:
            for sid in list(connection.subs):
                del connection.subs[sid]
                connection.send(['CLOSED', sid, 'blocked: fixture maintenance'])

    def live(self):
        with self.lock:
            return [c for c in self.connections if c.subs and not c.black_hole]

    def close(self):
        self.closing.set()
        self.listener.close()
        with self.lock:
            for connection in list(self.connections):
                connection.close()


class Client:
    def __init__(self, binary):
        self.process = subprocess.Popen([binary, BUNKER_SECRET], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, text=True, bufsize=1)
        self.lock = threading.Lock()
        self.pubkey, self.bunker = self.process.stdout.readline().split()
        self.replies = collections.Counter()
        self.arrived = threading.Condition()

    def call(self, line):
        with self.lock:
            self.process.stdin.write(line + '\n')
            self.process.stdin.flush()
            return json.loads(self.process.stdout.readline())

    def request(self, name, offset=0):
        return self.call('req %s %d' % (name, int(time.time()) + offset))

    def on_reply(self, event):
        if event['kind'] != 24133 or ['p', self.pubkey] not in event['tags']:
            return
        reply = self.call('open ' + event['content'])
        with self.arrived:
            self.replies[reply['id']] += 1
            self.arrived.notify_all()

    def wait(self, name, seconds=20):
        with self.arrived:
            assert self.arrived.wait_for(lambda: self.replies[name], seconds), \
                'no reply to %s: %s' % (name, dict(self.replies))


def main():
    daemon, fixture = map(os.path.abspath, sys.argv[1:3])
    client = Client(fixture)
    relay = Relay(client.on_reply)
    with tempfile.TemporaryDirectory(prefix='signet-live-sub-') as tmp:
        root = pathlib.Path(tmp)
        (root / 'master').write_text('0123456789abcdef' * 4 + '\n')
        (root / 'bunker').write_text(BUNKER_SECRET + '\n')
        (root / 'master').chmod(0o400)
        (root / 'bunker').chmod(0o600)
        with socket.create_server(('127.0.0.1', 0)) as probe:
            port = probe.getsockname()[1]
        (root / 'signet.conf').write_text(
            f'[server]\nhealth_port={port}\n[store]\ndb_path={root}/signet.db\n'
            f'[nostr]\nrelays={relay.url}\n[bootstrap]\nport=0\n[audit]\nstdout=false\n')
        env = {k: v for k, v in os.environ.items() if not k.startswith('SIGNET_')}
        env.update(SIGNET_DB_KEY_FILE=str(root / 'master'),
                   SIGNET_BUNKER_NSEC_FILE=str(root / 'bunker'),
                   NOSTR_WS_PING_SECONDS='1', NOSTR_WS_HANGUP_SECONDS='3')
        env.pop('NOSTR_TEST_MODE', None)

        def ready():
            try:
                with urllib.request.urlopen('http://127.0.0.1:%d/ready' % port, timeout=5) as r:
                    return r.status == 200
            except urllib.error.HTTPError:
                return False
            except OSError:
                return None  # listener not up yet

        def await_ready(want, seconds=20):
            deadline = time.monotonic() + seconds
            while ready() is not want:
                assert process.poll() is None, 'signetd exited'
                assert time.monotonic() < deadline, '/ready never became %s' % want
                time.sleep(0.05)

        # A client 100 s ahead of us is inside signetd's accepted skew.
        relay.publish(client.request('backlog-ahead', 100))
        relay.publish(client.request('backlog'))
        names = ['backlog-ahead', 'backlog']
        log = open(root / 'signetd.log', 'wb')
        process = subprocess.Popen([daemon, '-c', str(root / 'signet.conf')], env=env,
                                   stdout=log, stderr=subprocess.STDOUT)
        pid = process.pid
        try:
            def live(name, offset=0):
                names.append(name)
                relay.publish(client.request(name, offset))
                client.wait(name)

            await_ready(True)
            client.wait('backlog-ahead')
            client.wait('backlog')
            live('after-eose')
            # Two drops close together: the reconnect refire alone must resume.
            for name in ('after-first-drop', 'after-second-drop'):
                relay.live()[0].close()
                await_ready(False)
                await_ready(True)
                live(name)
                live(name + '-slow-clock', -5)
            # Idle across several relay ping/read-deadline cycles.
            connection = relay.live()[0]
            before = connection.pongs
            time.sleep(READ_DEADLINE * 2)
            assert relay.live() == [connection], 'idle connection did not survive'
            assert connection.pongs > before + 3, 'signetd did not answer pings'
            live('after-idle')
            # Half-open: nothing arrives and nothing is closed.
            connection.black_hole = True
            names.append('during-half-open')
            relay.publish(client.request('during-half-open'))
            await_ready(False)
            await_ready(True)
            client.wait('during-half-open')
            live('after-half-open')

            # A refusal libnostr would hold until reconnect, on a healthy socket.
            relay.refuse(relay.live()[0])
            await_ready(False)
            await_ready(True)
            live('after-closed')

            live('barrier')  # any earlier duplicate reply has been sent by now
            assert all(client.replies[n] == 1 for n in names), dict(client.replies)
            assert all(s <= time.time() - 60 for s in relay.sinces), relay.sinces
            assert len(relay.live()) == 1 and len(relay.live()[0].subs) == 1, 'REQs accumulated'
            assert process.poll() is None and process.pid == pid
            print('live-sub: %d requests, %d REQs, one pid (%d): PASS' %
                  (len(names), len(relay.sinces), pid))
        except BaseException:
            log.flush()
            print((root / 'signetd.log').read_text(errors='replace')[-6000:], file=sys.stderr)
            raise
        finally:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            log.close()
            relay.close()
            client.process.stdin.close()
            client.process.wait(timeout=5)
        assert process.returncode == 0, process.returncode


if __name__ == '__main__':
    main()
