#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Real Signet custody, a private relay and a separate loopback FIPS node."""
import contextlib
import json
import os
from pathlib import Path
import queue
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import parse_qs, urlsplit

from test_backend_admission_daemon import CryptoPeer
from test_relay_pool_wire import Relay

SERVER_KEY = '0' * 63 + '3'
MESH_KEY = '0' * 63 + '4'
PORT = 4846


class Lines:
    def __init__(self, stream):
        self.messages = queue.Queue()
        self.lines = []

        def read():
            for line in stream:
                self.lines.append(line.rstrip())
                self.messages.put(line.rstrip())
            self.messages.put(None)

        self.reader = threading.Thread(target=read, daemon=True)
        self.reader.start()

    def until(self, match, timeout=15):
        deadline = time.monotonic() + timeout
        while True:
            try:
                line = self.messages.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                raise AssertionError('timed out waiting for fixture output') from None
            assert line is not None, 'fixture exited before expected output'
            if match(line):
                return line


class Mesh:
    def __init__(self, program, server, port, udp, root, env):
        self.process = subprocess.Popen(
            [program, server, str(PORT), str(port), str(udp), str(root), MESH_KEY],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env)
        self.lines = Lines(self.process.stdout)

    def recv(self):
        return json.loads(self.lines.until(lambda _: True, timeout=17))

    def cmd(self, text):
        self.process.stdin.write(text + '\n')
        self.process.stdin.flush()
        return self.recv()

    def send(self, frame):
        assert self.cmd(json.dumps(frame, separators=(',', ':'))) == 'ok'

    def subscribe(self, author):
        self.send(['REQ', 'signet', {'kinds': [24133], '#p': [author], 'since': int(time.time()) - 10}])
        assert self.cmd('recv') == ['EOSE', 'signet']

    def request(self, event):
        self.send(['EVENT', event])
        assert self.cmd('recv') == ['OK', event['id'], True, '']

    def response(self, crypto, actor):
        msg = self.cmd('recv')
        assert isinstance(msg, list) and msg[:2] == ['EVENT', 'signet'], 'expected mesh reply'
        return crypto.call(dict(op='open-nip46', actor=actor, event=msg[2]))['response']

    def close(self):
        self.process.stdin.close()
        try:
            assert self.process.wait(timeout=10) == 0
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise
        finally:
            self.lines.reader.join(timeout=2)
            self.process.stdout.close()


def file_secret(path, value):
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), 'w') as f:
        f.write(value + '\n')


def config(root, relay, crypto, fips):
    return (
        f'[server]\nhealth_port=0\n[store]\ndb_path={root}/signet.db\n'
        f'[nostr]\nrelays={relay}\nprovisioner_pubkeys={crypto.ready["operator_pubkey"]}\n'
        f'[policy_defaults]\npolicy_file={root}/policies.conf\n'
        '[bootstrap]\nport=0\n[dbus]\nunix_enabled=false\ntcp_enabled=false\n'
        '[nip5l]\nenabled=false\n[ssh_agent]\nenabled=false\n'
        '[passkeys]\nenabled=false\nvirtual_ctap=false\n'
        '[audit]\nstdout=true\n' + fips
    )


@contextlib.contextmanager
def running(daemon, ctl, root, crypto, env, fips):
    subscriptions, replies = queue.Queue(), queue.Queue()
    active = {}
    cli = {}

    def handle(relay, message):
        if message[0] == 'REQ':
            assert crypto.ready['bunker_pubkey'] in message[2]['#p']
            relay.send(['EOSE', message[1]])
            subscriptions.put(message[1])
            active['sid'] = message[1]
        elif message[0] == 'EVENT':
            event = message[1]
            relay.send(['OK', event['id'], True, ''])
            if event['kind'] == 1059 and cli:
                cli['relay'].send(['EVENT', cli['sid'], event])
            elif event['kind'] in (24133, 1059):
                replies.put(event)

    relay = Relay(handle)
    cfg = root / 'signet.conf'
    cfg.write_text(config(root, relay.url, crypto, fips))
    proc = subprocess.Popen([daemon, '-c', str(cfg)], env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    log = Lines(proc.stdout)

    def send(event):
        relay.send(['EVENT', active['sid'], event])

    def receive(actor, kind):
        event = replies.get(timeout=10)
        assert event['kind'] == kind
        op = 'open-nip46' if kind == 24133 else 'open'
        return crypto.call(dict(op=op, actor=actor, event=event))['response']

    def command(*args):
        def relay_cli(r, msg):
            if msg[0] == 'REQ':
                r.send(['EOSE', msg[1]])
                cli.update(relay=r, sid=msg[1])
            elif msg[0] == 'EVENT':
                r.send(['OK', msg[1]['id'], True, ''])
                send(msg[1])

        cli_relay = Relay(relay_cli)
        cli_conf = root / 'cli.conf'
        cli_conf.write_text(f'[nostr]\nrelays={cli_relay.url}\n'
                            f'bunker_pubkey={crypto.ready["bunker_pubkey"]}\n')
        try:
            cmd_env = dict(env, SIGNET_PROVISIONER_NSEC_FILE=str(root / 'operator.hex'))
            out = subprocess.run([ctl, '-c', str(cli_conf), *args], env=cmd_env,
                                 capture_output=True, text=True, timeout=20)
            assert out.returncode == 0, out.stderr
            return out.stdout
        finally:
            cli_relay.close()
            cli.clear()

    try:
        subscriptions.get(timeout=10)
        if 'enabled=true' in fips:
            log.until(lambda line: 'FIPS listener started' in line)
        yield send, receive, command, log, proc
    except BaseException:
        print('\n'.join(log.lines[-35:]), file=sys.stderr)
        raise
    finally:
        if proc.poll() is None:
            proc.terminate()
        try:
            assert proc.wait(timeout=15) == 0
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise
        finally:
            log.reader.join(timeout=2)
            proc.stdout.close()
            relay.close()


def failed_start(daemon, root, crypto, env, settings, expected):
    relay = Relay(lambda r, msg: r.send(['EOSE', msg[1]]) if msg[0] == 'REQ' else None)
    cfg = root / 'invalid.conf'
    cfg.write_text(config(root, relay.url, crypto, settings))
    try:
        proc = subprocess.run([daemon, '-c', str(cfg)], env=env, capture_output=True,
                              text=True, timeout=15)
        assert proc.returncode != 0 and expected in proc.stderr, proc.stderr
    finally:
        relay.close()


def provision_response(crypto, send, receive, agent, attempt=1):
    rid = f'provision-{agent}-{attempt}'
    send(intent(crypto, rid, 'agent/provision', {'agent_id': agent}))
    response = receive('operator', 1059)
    assert response['id'] == rid and 'result' in response
    return response['result']['bunker_uri']


def intent(crypto, rid, method, params):
    return crypto.call(dict(op='wrap', actor='operator', rumor_at=int(time.time()) + 45,
                            request=dict(jsonrpc='2.0', id=rid, method=method, params=params)))['event']


def nip46(crypto, actor, rid, method, params=()):
    return crypto.call(dict(op='nip46', actor=actor, rumor_at=int(time.time()) + 45,
                            request=dict(id=rid, method=method, params=list(params))))['event']


def endpoint(uri, node=None, port=PORT):
    parsed = urlsplit(uri)
    values = parse_qs(parsed.query, strict_parsing=True)
    assert parsed.scheme == 'bunker' and len(values.get('relay', [])) == 1
    if node:
        assert values.get('fips') == [node] and values.get('fips_port') == [str(port)]
    else:
        assert 'fips' not in values and 'fips_port' not in values
    return values['secret'][0]


def exercise(daemon, ctl, bridge, root, crypto, env):
    node = subprocess.check_output([bridge, SERVER_KEY], text=True, env=env).strip()
    mesh = subprocess.check_output([bridge, MESH_KEY], text=True, env=env).strip()
    yaml = root / 'node.yaml'
    root.joinpath('signet-state').mkdir(mode=0o700)
    root.joinpath('mesh-state').mkdir(mode=0o700)
    settings = f'[fips]\nenabled=true\nnode_yaml={yaml}\nstate_dir={root}/signet-state\n'
    failed_start(daemon, root, crypto, env, settings + 'port=65536\n', 'invalid [fips]')
    failed_start(daemon, root, crypto, env, settings, 'read node YAML')

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as local, \
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as remote:
        local.bind(('127.0.0.1', 0))
        remote.bind(('127.0.0.1', 0))
        udp, peer_udp = local.getsockname()[1], remote.getsockname()[1]
    yaml.write_text(f"transports: {{udp: {{bind_addr: '127.0.0.1:{udp}'}}}}\n"
                    f"peers: [{{npub: '{mesh}', addresses: "
                    f"[{{transport: udp, addr: '127.0.0.1:{peer_udp}'}}]}}]\n")
    key = root / 'mesh.hex'
    key.chmod(0o644)
    failed_start(daemon, root, crypto, env, settings, 'protected SIGNET_FIPS_NSEC_FILE')
    key.chmod(0o600)
    symlink = root / 'link.hex'
    symlink.symlink_to(key)
    failed_start(daemon, root, crypto, dict(env, SIGNET_FIPS_NSEC_FILE=str(symlink)),
                 settings, 'protected SIGNET_FIPS_NSEC_FILE')
    failed_start(daemon, root, crypto, dict(env, SIGNET_FIPS_NSEC_FILE=str(root / 'bunker.hex')),
                 settings, 'separate usable mesh key')

    port_text = f'port={PORT}\n'
    settings += port_text
    owner, other = 'boot', 'operator'
    author = crypto.ready['boot_pubkey']
    bunker = crypto.ready['bunker_pubkey']
    signed_input = json.dumps({'kind': 1, 'created_at': int(time.time()), 'tags': [], 'content': 'test'})
    with running(daemon, ctl, root, crypto, env, settings) as (send, receive, cli, log, proc):
        secret = endpoint(provision_response(crypto, send, receive, 'writer'), node)
        assert 'bunker_uri: [redacted;' in cli('provision', 'cli-agent')
        endpoint(cli_reissue_link(cli), node)
        send(intent(crypto, 'policy', 'agent/set-policy', {
            'agent_id': 'writer', 'policy': {'default': 'deny',
                'allow_clients': [author, crypto.ready['operator_pubkey']],
                'allow_methods': ['connect', 'ping', 'sign_event'],
                'allow_kinds': [1]},
        }))
        assert 'result' in receive('operator', 1059)
        # Pair without a subscription. After observing the committed decision,
        # disconnect, reconnect and prove the same author to take the held ack.
        client = Mesh(bridge, node, peer_udp, udp, root / 'mesh-state', env)
        try:
            assert client.recv() == 'ready'
            assert client.cmd('open') == 'ok'
            pair = nip46(crypto, owner, 'pair', 'connect', [bunker, secret])
            client.request(pair)
            audit = json.loads(log.until(lambda line: pair['id'] in line and
                                        '"route":"fips"' in line))['data']
            assert audit['status'] == 'ok' and audit['client_pubkey'] == author
            assert audit['fips_peer_npub'] == mesh
            assert client.cmd('close') == 'ok'
            assert client.cmd('open') == 'ok'
            client.subscribe(author)
            client.request(nip46(crypto, owner, 'prove', 'ping'))
            replies = [client.response(crypto, owner), client.response(crypto, owner)]
            assert {r['id']: r.get('result') for r in replies} == {'pair': 'ack', 'prove': 'pong'}

            # The pairing persists independently of delivery and is shared by both routes.
            send(nip46(crypto, owner, 'relay-ping', 'ping'))
            assert receive(owner, 24133).get('result') == 'pong'
            send(nip46(crypto, other, 'spent', 'connect', [bunker, secret]))
            assert 'mismatch' in receive(other, 24133).get('error', '')

            # Re-provision the same agent for an independent test client.
            second = endpoint(provision_response(crypto, send, receive, 'writer', attempt=2), node)
            send(nip46(crypto, other, 'pair-other', 'connect', [bunker, second]))
            assert receive(other, 24133).get('result') == 'ack'
            send(intent(crypto, 'fence', 'agent/writer-acquire',
                        {'agent_id': 'writer', 'writer_pubkey': author}))
            assert 'result' in receive('operator', 1059)
            shared = nip46(crypto, owner, 'once', 'sign_event', [signed_input])
            client.request(shared)
            signed = json.loads(client.response(crypto, owner)['result'])
            assert signed['kind'] == 1 and signed['content'] == 'test' and signed['sig']
            send(shared)
            log.until(lambda line: shared['id'] in line and 'replay_duplicate' in line)

            # Ingress on both routes while the reload signal is in flight.
            (root / 'signet.conf').write_text(config(root, running_relay(root), crypto,
                settings.replace(port_text, 'port=4847\n')))
            fips_ping = nip46(crypto, owner, 'parallel-fips', 'ping')
            relay_ping = nip46(crypto, owner, 'parallel-relay', 'ping')
            client.send(['EVENT', fips_ping])
            send(relay_ping)
            proc.send_signal(signal.SIGHUP)
            assert client.cmd('recv') == ['OK', fips_ping['id'], True, '']
            assert receive(owner, 24133).get('result') == 'pong'
            assert client.response(crypto, owner).get('result') == 'pong'
            log.until(lambda line: '[fips] port' in line and 'restart-only' in line)
            assert client.cmd('close') == 'ok'
            assert client.cmd('open') == 'ok'  # Fresh dial to the original port after reload.
            client.subscribe(crypto.ready['operator_pubkey'])
            refused = nip46(crypto, other, 'relay-pinned', 'ping')
            client.request(refused)
            log.until(lambda line: 'pin mismatch route=fips' in line and mesh in line)
            send(refused)
            assert receive(other, 24133).get('result') == 'pong'
            fresh = endpoint(provision_response(crypto, send, receive, 'writer', attempt=3), node)
            client.request(nip46(crypto, other, 'pair-other-fips', 'connect', [bunker, fresh]))
            assert client.response(crypto, other) == {'id': 'pair-other-fips', 'result': 'ack'}
            assert client.cmd('close') == 'ok'
            assert client.cmd('open') == 'ok'
            client.subscribe(crypto.ready['operator_pubkey'])
            client.request(nip46(crypto, other, 'wrong-writer', 'sign_event', [signed_input]))
            assert 'denied' in client.response(crypto, other).get('error', '')
            # A denial must not retain a fresh stream even though the client
            # is still bound to the agent when the custody fence refuses it.
            assert client.cmd('recv') == 'eof', 'bound denial earned paired status'

            send(intent(crypto, 'revoke', 'agent/revoke-client', {'client_pubkey': author}))
            assert 'result' in receive('operator', 1059)
            assert client.cmd('close') == 'ok'
            started = time.monotonic()
            assert client.cmd('open') == 'ok'
            client.subscribe(author)
            client.request(nip46(crypto, owner, 'revoked', 'sign_event', [signed_input]))
            assert 'no active NIP-46 session' in client.response(crypto, owner).get('error', '')
            assert client.cmd('recv') == 'eof', 'reply-only extended the prove deadline'
            assert time.monotonic() - started >= 9, 'reply-only connection closed before prove deadline'

            assert client.cmd('close') == 'ok'
            assert client.cmd('open') == 'ok'
            client.subscribe(crypto.ready['operator_pubkey'])
            client.request(nip46(crypto, other, 'logout', 'logout'))
            assert client.response(crypto, other).get('result') == 'ack'
            send(nip46(crypto, other, 'after-logout', 'ping'))
            assert 'no active NIP-46 session' in receive(other, 24133).get('error', '')

            assert client.cmd('close') == 'ok'
            assert client.cmd('open') == 'ok'
            # No subscription: the reply must remain held until stop cancels it.
            shutdown = nip46(crypto, other, 'shutdown', 'ping')
            client.request(shutdown)
            log.until(lambda line: shutdown['id'] in line and 'not_connected' in line)
            proc.terminate()
            assert proc.wait(timeout=15) == 0
            log.until(lambda line: 'FIPS NIP-46 reply not delivered' in line)
            # Immediate node stop drains the daemon; it does not promise that
            # a remote node observes a FIN after the local node has gone away.
        finally:
            client.close()


def cli_reissue_link(cli):
    output = cli('reissue-connect', 'cli-agent', '--show-secret')
    return next(line.split(': ', 1)[1] for line in output.splitlines()
                if line.startswith('bunker_uri: '))


def running_relay(root):
    # Preserve the running relay in the reload candidate.
    return next(line[7:] for line in (root / 'signet.conf').read_text().splitlines()
                if line.startswith('relays='))


def run(daemon, ctl, fixture, bridge=None):
    with tempfile.TemporaryDirectory(prefix='signet-fips-') as tmp:
        root = Path(tmp)
        (root / 'home').mkdir(mode=0o700)
        key = root / 'mesh.hex'
        file_secret(key, SERVER_KEY)
        env = {'PATH': os.defpath, 'HOME': str(root / 'home'),
               'SIGNET_DB_KEY_FILE': str(root / 'master.hex'),
               'SIGNET_BUNKER_NSEC_FILE': str(root / 'bunker.hex'),
               'SIGNET_FIPS_NSEC_FILE': str(key),
               'SIGNET_REQUIRE_ENCRYPTED_DB': 'false'}
        with (root / 'crypto.stderr').open('wb') as err:
            crypto = CryptoPeer(fixture, root, env, err)
            try:
                if bridge:
                    exercise(daemon, ctl, bridge, root, crypto, env)
                else:
                    failed_start(daemon, root, crypto, env,
                                 f'[fips]\nenabled=true\nnode_yaml={root}/node.yaml\n',
                                 'FIPS support was not built')
                with running(daemon, ctl, root, crypto, env, '') as (send, receive, cli, _, _):
                    endpoint(provision_response(crypto, send, receive, 'relay-only'))
                    assert 'bunker_uri: [redacted;' in cli('provision', 'cli-agent')
                    endpoint(cli_reissue_link(cli))
            finally:
                crypto.close()
    print('Signet FIPS wire + persistent custody: PASS' if bridge else
          'Signet without FIPS: enablement rejected, relay provision unchanged')


if __name__ == '__main__':
    run(*map(os.path.abspath, sys.argv[1:]))
