#!/usr/bin/env python3
"""Opt-in macOS energy probe for a C-C fipsd pair (nostrc-u19cz.25, wave 42).

The pair is brought up as perf_loopback.run_pair does (linked, XK proven), then
the window is either idle (no traffic: the daemons' periodic timers only) or
light paced traffic through fipsd_perf_native. Per daemon, the
proc_pid_rusage(RUSAGE_INFO_V6) and PROC_PIDTASKINFO deltas over the window
give CPU ms/s, interrupt and package-idle wakeups/s, context switches/s and
Apple's per-process energy estimate (ri_energy_nj, mW). No root needed.
--sched-stats also runs the daemons with GOF_SCHED_STATS=1 and reads the
control socket's sched_stats over an idle window. Take the perf lock around
it (lockf /tmp/<lock> caffeinate -ims); it does not take the lock itself.

usage: perf_energy.py --fipsd F --native-tool T --mode idle|light --seconds N
                      [--rate MBPS] [--workers N|default] [--interval S]
                      [--sched-stats] --out FILE
"""
import argparse, ctypes, json, os, shutil, socket, subprocess, sys, tempfile, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import perf_loopback as pl  # noqa: E402
from udp_interop import Daemon, Node, Failure, NativeFlow, reserve_port, fixture_key_config  # noqa: E402

if sys.platform != 'darwin':
    sys.exit('perf_energy.py: macOS only (proc_pid_rusage)')
libc = ctypes.CDLL('/usr/lib/libSystem.B.dylib', use_errno=True)


class Timebase(ctypes.Structure):
    _fields_ = [('numer', ctypes.c_uint32), ('denom', ctypes.c_uint32)]


tb = Timebase()
libc.mach_timebase_info(ctypes.byref(tb))
MACH_NS = tb.numer / tb.denom
FIELDS = {'user': 0, 'system': 1, 'pkg_idle_wkups': 2, 'interrupt_wkups': 3,
          'instructions': 29, 'cycles': 30, 'billed_energy': 31, 'energy_nj': 40, 'penergy_nj': 41}


def sample(pid):
    buf = (ctypes.c_uint8 * 1024)()
    if libc.proc_pid_rusage(pid, 6, buf) != 0:
        raise OSError(ctypes.get_errno(), f'proc_pid_rusage({pid})')
    words = (ctypes.c_uint64 * 100).from_buffer(buf, 16)
    out = {k: int(words[i]) for k, i in FIELDS.items()}
    out['user'] *= MACH_NS
    out['system'] *= MACH_NS
    ti = (ctypes.c_uint8 * 96)()
    if libc.proc_pidinfo(pid, 4, ctypes.c_uint64(0), ti, 96) != 96:
        raise OSError(ctypes.get_errno(), f'proc_pidinfo({pid})')
    ints = (ctypes.c_int32 * 12).from_buffer(ti, 48)
    out['syscalls_mach'], out['syscalls_unix'], out['csw'], out['threads'] = ints[6], ints[7], ints[8], ints[9]
    out['t'] = time.monotonic()
    return out


def rates(a, b):
    dt = b['t'] - a['t']
    d = {k: b[k] - a[k] for k in a if k not in ('t', 'threads')}
    return {'seconds': dt, 'threads': b['threads'],
            'cpu_ms_per_s': (d['user'] + d['system']) / 1e6 / dt,
            'interrupt_wkups_per_s': d['interrupt_wkups'] / dt,
            'pkg_idle_wkups_per_s': d['pkg_idle_wkups'] / dt,
            'csw_per_s': d['csw'] / dt,
            'syscalls_per_s': (d['syscalls_mach'] + d['syscalls_unix']) / dt,
            'energy_mw': d['energy_nj'] / 1e6 / dt,
            'billed_energy_per_s': d['billed_energy'] / dt}


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--fipsd', required=True)
    p.add_argument('--native-tool', required=True)
    p.add_argument('--mode', choices=('idle', 'light'), required=True)
    p.add_argument('--seconds', type=float, required=True)
    p.add_argument('--rate', type=float, default=1.0)
    p.add_argument('--workers', default='2')
    p.add_argument('--interval', type=float, default=60.0)
    p.add_argument('--settle', type=float, default=10.0)
    p.add_argument('--out', required=True)
    p.add_argument('--sched-stats', action='store_true')
    a = p.parse_args()
    a.fipsd = str(Path(a.fipsd).resolve(strict=True))
    env = dict(os.environ, NO_COLOR='1')
    env.pop('FIPSD_WORKERS', None)
    if a.sched_stats:
        env['GOF_SCHED_STATS'] = '1'
    if a.workers != 'default':
        env['FIPSD_WORKERS'] = a.workers
    root = Path(tempfile.mkdtemp(prefix='fips-energy-', dir='/tmp'))
    nodes, apis, ports, flow, result, failure = [], [], [], None, {}, None
    try:
        for i in range(2):
            ctl, api = root / f'{i}.sock', root / f'{i}a.sock'
            port = reserve_port(socket.AF_INET)
            while port in ports:
                port = reserve_port(socket.AF_INET)
            config = fixture_key_config(root / f'{i}.yaml', str(i + 1) * 64)
            config.write_text(f"""node:
  identity: {{persistent: true}}
  control: {{enabled: true, socket_path: '{ctl}'}}
  native_api: {{enabled: true, socket_path: '{api}'}}
  rekey: {{after_secs: 3600}}
tun: {{enabled: false}}
dns: {{enabled: false}}
transports:
  udp: {{bind_addr: '127.0.0.1:{port}'}}
""")
            d = Daemon(f'c{i}', [a.fipsd, '-c', str(config)], env, root)
            nodes.append(Node(f'c{i}', d, ctl)); apis.append(api); ports.append(port)
            d.await_log('fipsd running', time.monotonic() + 45)
            d.await_log('native api socket listening', time.monotonic() + 45)
        for n in nodes:
            n.npub = pl.wait(nodes, 'identity', lambda: n.query('show_status'))['npub']
        nodes[0].deadline = None
        nodes[0].query('connect', {'npub': nodes[1].npub, 'address': f'127.0.0.1:{ports[1]}', 'transport': 'udp'})

        def linked():
            for n in nodes:
                links, peers = n.query('show_links')['links'], n.query('show_peers')['peers']
                if len(links) != 1 or len(peers) != 1 or links[0]['state'] != 'active':
                    return False
            return True
        pl.wait(nodes, 'link', linked)
        flow = NativeFlow(apis[0], nodes[1].npub, 4243)
        flow.send(b'energy XK setup')

        def established():
            return all(len(s := n.query('show_sessions')['sessions']) == 1 and s[0]['state'] == 'established'
                       for n in nodes)
        pl.wait(nodes, 'XK', established)
        flow.close(); flow = None
        pids = [n.daemon.proc.pid for n in nodes]
        result['workers_log'] = [next((l for l in n.daemon.text().splitlines() if 'worker(s)' in l), None)
                                 for n in nodes]
        result['kqueue_fds'] = [subprocess.run(['lsof', '-p', str(pid)], capture_output=True, text=True).stdout.count('KQUEUE')
                                for pid in pids]
        time.sleep(a.settle)  # setup bursts (bloom, tree, MMP warm-up) out of the window
        if a.mode == 'idle':
            if a.sched_stats:
                [n.query('sched_stats', {'reset': True}) for n in nodes]
            marks = [[sample(pid) for pid in pids]]
            end = time.monotonic() + a.seconds
            while True:  # measurement window; the daemons run untouched meanwhile
                left = end - time.monotonic()
                if left <= 0:
                    break
                time.sleep(min(a.interval, left))
                for n in nodes:
                    if not n.daemon.alive():
                        raise Failure(f'{n.name} exited')
                marks.append([sample(pid) for pid in pids])
            if a.sched_stats:
                result['sched_stats'] = [n.query('sched_stats') for n in nodes]
            result['intervals'] = [[rates(x, y) for x, y in zip(m0, m1)] for m0, m1 in zip(marks, marks[1:])]
            result['window'] = [rates(x, y) for x, y in zip(marks[0], marks[-1])]
        else:
            marks = {}
            cmd = [a.native_tool, str(apis[0]), str(apis[1]), nodes[1].npub, str(a.seconds), '100',
                   str(a.rate), '4300']

            def on_marker(name, driver_pid):
                marks[name] = [sample(pid) for pid in pids]
            stdout, _, _ = pl.run_driver(cmd, pids, timeout=a.seconds + 120, on_marker=on_marker)
            row = json.loads(stdout)
            result['traffic'] = {k: row.get(k) for k in ('offered_mbps', 'throughput_mbps', 'loss_fraction',
                                                       'sent', 'received')}
            result['window'] = [rates(x, y) for x, y in zip(marks['START'], marks['END'])]
            for w in result['window']:
                w['cpu_us_per_delivered'] = (w['cpu_ms_per_s'] * w['seconds'] * 1e3 / row['received']
                                             if row.get('received') else None)
        result['args'] = vars(a)
    except BaseException as e:
        failure = e
    finally:
        if flow:
            flow.close()
        for n in nodes:
            rc = n.daemon.stop(10)
            if rc != 0 or n.daemon.forced:
                failure = failure or Failure(f'{n.name}: rc={rc} forced={n.daemon.forced}')
        if failure:
            for n in nodes:
                print(f'--- {n.name} ---\n{n.daemon.text()[-3000:]}', file=sys.stderr)
            raise failure
        shutil.rmtree(root, ignore_errors=True)
    Path(a.out).write_text(json.dumps(result, indent=1))
    w = result['window']
    print(f"{a.mode} {Path(a.out).stem}: " + ' | '.join(
        f"cpu {x['cpu_ms_per_s']:.3f} ms/s intr {x['interrupt_wkups_per_s']:.1f}/s pkgidle {x['pkg_idle_wkups_per_s']:.1f}/s "
        f"csw {x['csw_per_s']:.1f}/s E {x['energy_mw']:.3f} mW" for x in w), flush=True)


if __name__ == '__main__':
    main()
