#!/usr/bin/env python3
"""Source contracts + refusal-unit tests; --compose invokes the real Compose parser."""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
DEPLOY = ROOT / 'signet/deploy'
spec = importlib.util.spec_from_file_location('signet_ops', DEPLOY / 'ops.py')
ops = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ops)
try:
    ops.require_jsonschema()
except RuntimeError as error:
    print(f'deployment_contract: missing capability: {error}', file=sys.stderr)
    sys.exit(1)
try:
    import yaml
except ModuleNotFoundError as error:
    if error.name != 'yaml':
        raise
    print('deployment_contract: missing capability: missing python3 module yaml; '
          'install python3-yaml or pip install PyYAML', file=sys.stderr)
    sys.exit(1)
COMPOSE = '--compose' in sys.argv
if COMPOSE:
    sys.argv.remove('--compose')


class DeploymentContracts(unittest.TestCase):
    def test_ops_help_without_jsonschema(self):
        result = subprocess.run([sys.executable, '-S', str(DEPLOY / 'ops.py'), '--help'],
                                text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('usage:', result.stdout)

    def test_deployment_capability_failure_without_jsonschema(self):
        result = subprocess.run([sys.executable, '-S', str(Path(__file__).resolve())],
                                text=True, capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr, 'deployment_contract: missing capability: '
                         'missing python3 module jsonschema; '
                         'install python3-jsonschema or pip install jsonschema\n')

    def test_deployment_capability_failure_without_yaml(self):
        result = subprocess.run(
            [sys.executable, '-c',
             'import runpy, sys; sys.modules["yaml"] = None; '
             'runpy.run_path(sys.argv[1], run_name="__main__")',
             str(Path(__file__).resolve())], text=True, capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr, 'deployment_contract: missing capability: '
                         'missing python3 module yaml; '
                         'install python3-yaml or pip install PyYAML\n')

    def test_missing_jsonschema_refused(self):
        with patch.dict(sys.modules, {'jsonschema': None}):
            with self.assertRaisesRegex(RuntimeError, '^missing python3 module jsonschema; '
                                        'install python3-jsonschema or pip install jsonschema$'):
                ops.bundle()

    def test_jsonschema_dependency_error_not_masked(self):
        with patch('builtins.__import__', side_effect=ModuleNotFoundError(name='referencing')):
            with self.assertRaises(ModuleNotFoundError):
                ops.require_jsonschema()

    def test_docker_security_options(self):
        d = (ROOT / 'signet/Dockerfile').read_text()
        for required in ('SIGNET_PASSKEYS=OFF', '-DSIGNET_USE_SQLCIPHER=ON',
                         '-DSIGNET_ENABLE_TEST_HOOKS=OFF', 'AS test',
                         'build-meson-sqlite', 'build-meson-sqlcipher',
                         'ldd /usr/local/bin/signetd', 'ldd /usr/local/bin/signetctl',
                         'ldd /usr/local/bin/signet-inspect-store',
                         'USER 10001:10001', '"/etc/signet/signet.conf"'):
            self.assertIn(required, d)
        self.assertNotIn('setcap', d)
        self.assertNotIn('ENV SIGNET_DB_KEY', d)

    def test_root_configure_dependencies(self):
        # fipsd is enabled by the root CMake configure used by both routes.
        for relative in ('signet/Dockerfile', '.github/workflows/signet-ci.yml'):
            self.assertIn('libyaml-dev', (ROOT / relative).read_text(), relative)

    def test_preflight_refuses_plaintext_relays(self):
        with tempfile.TemporaryDirectory() as t:
            home = Path(t)
            (home / 'config').mkdir()
            (home / 'secrets').mkdir()
            for name in ('db.key', 'bunker.nsec', 'backup.key'):
                (home / 'secrets' / name).write_text('fixture')
            (home / 'config/signet.conf').write_text('[nostr]\nrelays=wss://relay.example,ws://127.0.0.1:1\n')
            with patch.object(ops, 'HOME', home), patch.object(ops, 'bundle', return_value=(home, {}, {})), \
                 patch.object(ops, 'storage'), patch.object(ops, 'owned'), patch.object(ops, 'run'), \
                 patch.object(ops, 'compose') as compose:
                with self.assertRaisesRegex(RuntimeError, 'production requires wss:// relays'):
                    ops.preflight(starting=False, images=False)
                compose.assert_not_called()

    def test_secret_environment_refused(self):
        with tempfile.TemporaryDirectory() as t:
            p = Path(t) / 'deploy.env'
            for value in ('SIGNET_DB_KEY=secret', 'COMPOSE_FILE=evil.yml', 'SIGNET_HEALTH_PORT=$(id)',
                          'SIGNET_HEALTH_PORT=8080\nSIGNET_HEALTH_PORT=8081'):
                p.write_text(value)
                with self.assertRaises(RuntimeError):
                    ops.env_file(p, {'SIGNET_HEALTH_PORT'})
            p.write_text('SIGNET_HEALTH_PORT=8080\n')
            self.assertEqual(ops.env_file(p, {'SIGNET_HEALTH_PORT'}), {'SIGNET_HEALTH_PORT': '8080'})

    def documented_deploy_env(self):
        """The deploy.env block the operator runbook tells owners to install."""
        text = (DEPLOY / 'README.md').read_text()
        marker = '`deploy.env` uses unquoted'
        start = text.index('```dotenv\n', text.index(marker)) + len('```dotenv\n')
        return text[start:text.index('```', start)]

    def test_documented_deploy_env_accepted(self):
        # nostrc-vqbag: preflight refused the runbook's SIGNET_MLOCK_MODE=required.
        documented = self.documented_deploy_env()
        self.assertIn('SIGNET_MLOCK_MODE=required', documented)
        with tempfile.TemporaryDirectory() as t:
            home = Path(t)
            (home / 'config').mkdir()
            (home / 'config/deploy.env').write_text(documented)
            with patch.object(ops, 'HOME', home):
                values = ops.site()
        self.assertEqual(values['SIGNET_MLOCK_MODE'], 'required')
        self.assertEqual(values['SIGNET_HEALTH_PORT'], '8080')

    def test_mlock_mode_values(self):
        with tempfile.TemporaryDirectory() as t:
            home = Path(t)
            (home / 'config').mkdir()
            env = home / 'config/deploy.env'
            with patch.object(ops, 'HOME', home):
                for mode in ('required', 'best-effort', 'off'):
                    env.write_text(f'SIGNET_HEALTH_PORT=8080\nSIGNET_MLOCK_MODE={mode}\n')
                    self.assertEqual(ops.site()['SIGNET_MLOCK_MODE'], mode)
                for bad in ('Required', 'required ', 'strict', ''):
                    env.write_text(f'SIGNET_HEALTH_PORT=8080\nSIGNET_MLOCK_MODE={bad}\n')
                    with self.subTest(mode=bad), self.assertRaises(RuntimeError):
                        ops.site()

    def test_stop_quarantine_and_missing_receipt(self):
        with tempfile.TemporaryDirectory() as t:
            volume = Path(t)
            (volume / 'state').mkdir()
            stop = volume / 'last-stop.json'
            original = Path.read_text
            def read(path, *a, **kw):
                if str(path) == '/proc/sys/kernel/random/boot_id':
                    return 'boot-one'
                return original(path, *a, **kw)
            with patch.object(ops, 'VOLUME', volume), patch.object(ops, 'STOP', stop), patch.object(Path, 'read_text', read):
                ops.wait_rule()  # genuinely fresh store
                (volume / 'state/signet.db').touch()
                with self.assertRaises(RuntimeError):
                    ops.wait_rule()
                for elapsed, passes in [(150, False), (269, False), (271, True), (-10, False)]:
                    stop.write_text(json.dumps({'wall_time': time.time() - elapsed,
                                               'monotonic': time.monotonic() - elapsed, 'boot_id': 'boot-one'}))
                    if passes:
                        ops.wait_rule()
                    else:
                        with self.assertRaises(RuntimeError):
                            ops.wait_rule()

    def test_volume_absence_precedes_state_creation(self):
        with patch.object(ops, 'run', side_effect=subprocess.CalledProcessError(1, ['findmnt'])):
            with self.assertRaises(subprocess.CalledProcessError):
                ops.storage({})

    def test_wrong_volume_uuid_refused(self):
        output = subprocess.CompletedProcess([], 0, json.dumps({'filesystems': [
            {'target': '/srv/signet', 'source': '/dev/sdz', 'uuid': 'wrong', 'fstype': 'ext4'}]}))
        with patch.object(ops, 'run', return_value=output):
            with self.assertRaisesRegex(RuntimeError, 'UUID'):
                ops.storage({'volume': {'filesystem_uuid': 'expected'}})

    def test_secret_symlink_refused(self):
        with tempfile.TemporaryDirectory() as t:
            p = Path(t) / 'secret'
            p.write_text('fixture-not-a-key')
            p.chmod(0o400)
            link = Path(t) / 'link'
            link.symlink_to(p)
            with self.assertRaises(RuntimeError):
                ops.owned(link, os.getuid(), 0o400)

    def test_uncertain_or_running_stop_refused(self):
        result = subprocess.CompletedProcess([], 0, 'container-id\n')
        with patch.object(ops, 'compose', return_value=result):
            for state in ({'Running': True, 'Restarting': False}, {'Running': False, 'Restarting': True}):
                inspected = subprocess.CompletedProcess([], 0, json.dumps([{'State': state}]))
                with patch.object(ops, 'run', return_value=inspected):
                    with self.assertRaises(RuntimeError):
                        ops.confirmed_stopped(Path('/unused'), {'profiles': []})
            with patch.object(ops, 'run', side_effect=subprocess.CalledProcessError(1, ['docker'])):
                with self.assertRaises(subprocess.CalledProcessError):
                    ops.confirmed_stopped(Path('/unused'), {'profiles': []})

    def test_upgrade_requires_candidate_preflight_even_offline(self):
        from types import SimpleNamespace
        current, candidate = Path('/current'), Path('/candidate')
        manifest = {'volume': {}, 'profiles': []}
        for offline in (False, True):
            with self.subTest(offline=offline):
                args = SimpleNamespace(action='upgrade', bundle=str(candidate), offline=offline)
                with patch.object(ops, 'preflight', side_effect=[
                        (current, manifest, {}), RuntimeError('local image digest mismatch')]) as preflight, \
                     patch.object(ops, 'bundle', return_value=(candidate, manifest, {})), \
                     patch.object(ops, 'compose') as compose, patch.object(ops, 'stop') as stop:
                    with self.assertRaisesRegex(RuntimeError, 'local image digest mismatch'):
                        ops.release(args)
                    preflight.assert_called_with(candidate, starting=False)
                    stop.assert_not_called()
                    if offline:
                        compose.assert_not_called()
                    else:
                        compose.assert_called_once_with(candidate, manifest, 'pull', 'signetd')

    def test_schema_changed_rollback_refused_before_stop(self):
        from types import SimpleNamespace
        previous = Path('/previous')
        manifest = {'volume': {}, 'upgrade': {'previous': str(previous),
                    'before': {'schema_version': 1}, 'after': {'schema_version': 2}}}
        args = SimpleNamespace(action='rollback-image', bundle=str(previous), confirm=None)
        with patch.object(ops, 'preflight', return_value=(Path('/current'), manifest, {})), \
             patch.object(ops, 'bundle', return_value=(previous, {'volume': {}}, {})), \
             patch.object(ops, 'inspect_store', return_value={'schema_version': 2}), \
             patch.object(ops, 'stop') as stop:
            with self.assertRaisesRegex(RuntimeError, 'schema changed'):
                ops.release(args)
            stop.assert_not_called()

    def test_proxy_contract(self):
        c = (DEPLOY / 'Caddyfile').read_text()
        for required in ('admin off', 'auto_https disable_redirects',
                         'path /bootstrap /challenge /auth', 'header_up X-Forwarded-Proto https',
                         'max_size 8KB', 'disable_http_challenge', 'rate_limit',
                         'path /challenge', 'key {remote_host}', 'events 20', 'window 1m'):
            self.assertIn(required, c)
        self.assertNotIn('/health', c)

    def test_compose_source_bind_mounts(self):
        paths = [ROOT / 'signet/docker-compose.yml', *sorted(DEPLOY.glob('compose.*.yml'))]
        for path in paths:
            config = yaml.safe_load(path.read_text())
            for name, service in config['services'].items():
                for mount in service.get('volumes', []):
                    with self.subTest(path=path.name, service=name, mount=mount):
                        # Short syntax cannot explicitly disable host-path creation.
                        self.assertIsInstance(mount, dict)
                        if mount['type'] == 'bind':
                            self.assertIs(mount.get('bind', {}).get('create_host_path'), False)

    def assert_compose_profile_contract(self, config):
        daemon = config['services']['signetd']
        self.assertEqual(daemon['network_mode'], 'host')
        self.assertEqual(daemon['restart'], 'no')
        self.assertEqual(daemon['cap_drop'], ['ALL'])
        self.assertTrue(daemon['read_only'])
        self.assertFalse(set(daemon) & {'build', 'ports', 'cap_add', 'privileged'})
        self.assertNotIn('SIGNET_PROVISIONER_PUBKEYS', daemon['environment'])
        # Compose's JSON serializer omits zero-valued soft/hard fields.
        self.assertEqual(daemon['ulimits']['core'].get('hard', 0), 0)
        self.assertEqual(daemon['ulimits']['core'].get('soft', 0), 0)
        for name, service in config['services'].items():
            for mount in service.get('volumes', []):
                if mount['type'] == 'bind':
                    # Some Compose versions omit the false/default value in JSON.
                    # The source contract above still requires explicit false.
                    self.assertIs(mount.get('bind', {}).get('create_host_path', False), False,
                                  f'{name}: {mount["target"]}: create_host_path must not be true')
        conf = next(v for v in daemon['volumes'] if v['target'] == '/etc/signet')
        self.assertFalse(conf.get('read_only', False))
        service = config['services']['signet-ops']
        self.assertEqual(service['network_mode'], 'none')
        self.assertFalse(any('bunker' in v['source'] for v in service['volumes']))
        self.assertTrue(service['healthcheck']['disable'])

    def test_compose_rendered_without_create_host_path(self):
        # Minimal config JSON with create_host_path stripped from every bind.
        config = json.loads((ROOT / 'signet/tests/fixtures/compose-no-create-host-path.json').read_text())
        self.assert_compose_profile_contract(config)

    def test_compose_rendered_create_host_path_true_rejected(self):
        config = json.loads((ROOT / 'signet/tests/fixtures/compose-no-create-host-path.json').read_text())
        for name, service in config['services'].items():
            for mount in service['volumes']:
                with self.subTest(service=name, target=mount['target']):
                    mount['bind']['create_host_path'] = True
                    with self.assertRaisesRegex(AssertionError, 'create_host_path must not be true'):
                        self.assert_compose_profile_contract(config)
                    del mount['bind']['create_host_path']

    def test_compose_profiles(self):
        print(subprocess.check_output(['docker', 'compose', 'version'], text=True).strip(), flush=True)
        with tempfile.TemporaryDirectory() as t:
            env = Path(t) / 'release.env'
            env.write_text('SIGNET_IMAGE=ghcr.io/test/signet@sha256:' + '1'*64 + '\n'
                           'CADDY_IMAGE=caddy@sha256:' + '2'*64 + '\n'
                           'SIGNET_HEALTH_PORT=18080\nSIGNET_ENROLLMENT_HOST=signet.example.org\nSIGNET_UHID_GID=123\n')
            for profiles in ([], ['passkeys'], ['bootstrap'], ['passkeys', 'ctap'], ['passkeys', 'ctap', 'bootstrap']):
                command = ['docker', 'compose', '--env-file', str(env), '-f', str(ROOT / 'signet/docker-compose.yml')]
                for profile in profiles:
                    command += ['-f', str(DEPLOY / ('compose.' + profile + '.yml'))]
                command += ['--profile', '*', 'config', '--format', 'json']
                config = json.loads(subprocess.check_output(command, text=True,
                                  env={k: v for k, v in os.environ.items() if not k.startswith(('SIGNET_', 'COMPOSE_', 'CADDY_'))}))
                self.assert_compose_profile_contract(config)


if not COMPOSE:
    delattr(DeploymentContracts, 'test_compose_profiles')

if __name__ == '__main__':
    unittest.main()
