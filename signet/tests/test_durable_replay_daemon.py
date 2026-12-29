#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replay accepted wire events after SIGKILL, without the deployment wrapper."""
import contextlib
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import time

from test_backend_admission_daemon import CryptoPeer
from test_relay_pool_wire import Relay


@contextlib.contextmanager
def running(daemon, root, peer, env, generation):
    subscriptions, replies = queue.Queue(), queue.Queue()

    def handle(relay, message):
        if message[0] == 'REQ':
            relay.send(['EOSE', message[1]])
            assert {24133, 25910, 1059} <= set(message[2]['kinds'])
            assert peer.ready['bunker_pubkey'] in message[2]['#p']
            subscriptions.put(message[1])
        elif message[0] == 'EVENT':
            event = message[1]
            relay.send(['OK', event['id'], True, ''])
            if event['kind'] in (24133, 1059):
                replies.put(event)

    relay = Relay(handle)
    cfg = root / 'signet.conf'
    cfg.write_text(
        f'[server]\nhealth_port=0\n[store]\ndb_path={root}/signet.db\n'
        f'[nostr]\nrelays={relay.url}\nprovisioner_pubkeys={peer.ready["operator_pubkey"]}\n'
        f'[policy_defaults]\npolicy_file={root}/policies.conf\n'
        '[replay]\nmax_entries=3\n[bootstrap]\nport=0\n'
        '[dbus]\nunix_enabled=false\ntcp_enabled=false\n[nip5l]\nenabled=false\n'
        '[ssh_agent]\nenabled=false\n[passkeys]\nenabled=false\nvirtual_ctap=false\n'
        '[audit]\nstdout=true\n')
    log = root / f'daemon-{generation}.log'
    try:
        with log.open('wb') as output:
            process = subprocess.Popen([daemon, '-c', cfg], env=env,
                                       stdout=output, stderr=subprocess.STDOUT)
            try:
                sid = subscriptions.get(timeout=10)

                def send(event):
                    relay.send(['EVENT', sid, event])

                def receive(actor, kind):
                    event = replies.get(timeout=10)
                    assert event['kind'] == kind, f'unexpected reply kind: {event["kind"]}'
                    op = 'open-nip46' if kind == 24133 else 'open'
                    opened = peer.call(dict(op=op, actor=actor, event=event))
                    return opened['response']

                yield send, receive, log
            finally:
                # Do not give the daemon a shutdown/flush hook. Its next
                # process must recover markers from committed SQLite state.
                if process.poll() is None:
                    process.kill()
                process.wait(timeout=10)
    except BaseException:
        print(log.read_text(errors='replace')[-8000:], file=sys.stderr)
        raise
    finally:
        relay.close()


def run(daemon, crypto):
    with tempfile.TemporaryDirectory(prefix='signet-durable-replay-') as tmp:
        root = Path(tmp)
        home = root / 'home'
        home.mkdir(mode=0o700)
        env = {'PATH': os.defpath, 'HOME': str(home),
               'SIGNET_DB_KEY_FILE': str(root / 'master.hex'),
               'SIGNET_BUNKER_NSEC_FILE': str(root / 'bunker.hex'),
               'SIGNET_REQUIRE_ENCRYPTED_DB': 'false'}
        with (root / 'crypto.stderr').open('wb') as err:
            peer = CryptoPeer(crypto, root, env, err)
            try:
                exercise(daemon, root, peer, env)
            finally:
                peer.close()


def exercise(daemon, root, peer, env):
    bunker = peer.ready['bunker_pubkey']

    def intent(id_, method, params=None, *, actor='operator', op='wrap'):
        request = dict(jsonrpc='2.0', id=id_, method=method, params=params or {})
        # Stay inside skew but ahead of BOTH processes' live EOSE boundary.
        return peer.call(dict(op=op, actor=actor, request=request,
                              rumor_at=int(time.time()) + 60))['event']

    def nip46(id_, method, params=None, *, junk=False, offset=60):
        command = dict(op='nip46', actor='operator', rumor_at=int(time.time()) + offset,
                       request=dict(id=id_, method=method, params=params or []))
        if junk:
            command['junk'] = True
        return peer.call(command)['event']

    with running(daemon, root, peer, env, 1) as (send, receive, _):
        def mgmt(id_, event, actor='operator'):
            send(event)
            answer = receive(actor, 1059)
            assert answer.get('id') == id_ and 'result' in answer, (id_, answer.get('error'))
            return answer['result']

        adopt = intent('adopt', 'agent/adopt-existing', {'agent_id': 'owner'}, op='adopt-boot')
        mgmt('adopt', adopt)
        mgmt('policy', intent('policy', 'agent/set-policy', {
            'agent_id': 'owner', 'policy': {
                'default': 'deny',
                'allow_clients': [peer.ready['operator_pubkey']],
                'allow_methods': ['connect', 'ping'],
            },
        }))
        self_service = intent('reissue', 'agent/reissue-connect', {'agent_id': 'owner'}, actor='boot')
        secret = mgmt('reissue', self_service, 'boot')['connect_secret']
        connect = nip46('pair', 'connect', [bunker, secret])
        send(connect)
        assert receive('operator', 24133).get('result') == 'ack'
        del secret

        ping = nip46('ping-1', 'ping')
        send(ping)
        assert receive('operator', 24133).get('result') == 'pong'
        direct = intent('direct', 'agent/list', op='direct')
        mgmt('direct', direct)
        mgmt('grant-owner', intent('grant-owner', 'agent/provision', {'agent_id': 'grant-owner'}))
        mgmt('grant-policy', intent('grant-policy', 'agent/set-policy', {
            'agent_id': 'grant-owner', 'policy': {
                'default': 'deny', 'allow_clients': [peer.ready['boot_pubkey']],
                'allow_methods': ['credential.deliver'],
            },
        }))
        granted = intent('granted', 'credential/list', {'agent_id': 'grant-owner'}, actor='boot')
        mgmt('granted', granted, 'boot')

    if peer.ready['sqlcipher_available']:
        with (root / 'signet.db').open('rb') as db:
            assert db.read(16) != b'SQLite format 3\x00', 'daemon store was not encrypted'

    with running(daemon, root, peer, env, 2) as (send, receive, log):
        # Fresh replies are processing barriers, not absence-by-timeout. All
        # the retained events are still fresh and after the new live boundary.
        for event in (connect, ping):
            send(event)
        send(nip46('ping-2', 'ping'))
        answer = receive('operator', 24133)
        assert answer.get('id') == 'ping-2' and answer.get('result') == 'pong', (
            'NIP-46 replay executed after restart or fresh request was refused', answer.get('id'))
        audit = log.read_text(errors='replace')
        for event in (connect, ping):
            assert any(event['id'] in line and 'replay_duplicate' in line
                       for line in audit.splitlines()), 'replay not refused by marker'

        for event in (adopt, self_service, direct, granted):
            send(event)
        send(intent('barrier', 'agent/list', op='direct'))
        answer = receive('operator', 1059)
        assert answer.get('id') == 'barrier' and 'result' in answer, (
            'management replay replied after restart', answer.get('id'))

        # The default 120-second window still rejects stale requests.
        stale = nip46('stale', 'ping', offset=-121)
        send(stale)
        # Only one bound slot remains. An unparseable signed envelope must
        # not claim it and lock out the next legitimate request.
        junk = nip46('junk', 'ping', junk=True)
        send(junk)
        send(nip46('ping-3', 'ping'))
        answer = receive('operator', 24133)
        assert answer.get('id') == 'ping-3' and answer.get('result') == 'pong'
        # A paired client is charged to the bound budget (max_entries=3 here:
        # ping-1, ping-2, ping-3), not to the larger budget for senders with
        # no binding. The fourth request inside the window is refused.
        # A refused request gets no reply, so a management call (its own
        # lane) is the barrier that shows the daemon has handled it.
        over = nip46('ping-4', 'ping')
        send(over)
        send(intent('barrier-2', 'agent/list', op='direct'))
        answer = receive('operator', 1059)
        assert answer.get('id') == 'barrier-2' and 'result' in answer, answer.get('id')
        audit = log.read_text(errors='replace').splitlines()
        assert any(over['id'] in line and 'replay_full' in line for line in audit), (
            'a bound client was not charged to the bound replay budget')
        assert any(junk['id'] in line and 'decrypt_failed' in line for line in audit)
        assert any(stale['id'] in line and 'replay_too_old' in line for line in audit)
    print('durable replay: real daemon crash/restart; NIP-46 and all management lanes passed')


if __name__ == '__main__':
    run(*map(os.path.abspath, sys.argv[1:3]))
