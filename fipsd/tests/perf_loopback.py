#!/usr/bin/env python3
"""Opt-in same-host UDP/XK/native-API benchmark. No TUN, root, or relays.

The C traffic driver uses libfipsnative with BOTH implementations. Throughput
is delivered 1200-byte payload Mbit/s under unpaced offered load (loss reported); latency is
serial same-clock one-way and round-trip, not RTT/2. CPU accounting records
both the marked send window and the whole driver invocation; getrusage deltas
also record each child's full lifetime. Setup observations are outside traffic.

Stall exposure (nostrc-u19cz.23, wave 30 design 7.2): every row carries the
client driver's longest gap between reads and, on Linux, each process's
per-thread run delay (/proc/<pid>/task/*/schedstat) between the traffic
markers. --sched-stats (untimed placement traces only) runs the C daemons with
libgo's scheduler statistics on and reads them at the markers. --wake-bracket
runs libgo's idle wake-bracket probe instead of a daemon pair.
"""
import argparse
import bisect
import json
import os
from pathlib import Path
import platform
import re
import resource
import socket
import subprocess
import sys
import tempfile
import time
import threading

from udp_interop import Daemon, Node, Failure, ControlError, NativeFlow, reserve_port, fixture_key_config


def wait(nodes, description, predicate, seconds=45):
    deadline = time.monotonic() + seconds
    last = None
    while time.monotonic() < deadline:
        for node in nodes:
            if not node.daemon.alive():
                raise Failure(f'{node.name} exited during {description}')
            node.deadline = deadline
        try:
            last = predicate()
            if last:
                return last
        except (ControlError, OSError) as error:
            last = str(error)
        # Control snapshots are published once per tick by Rust; this is a
        # bounded readiness observation, not a timed traffic pacing loop.
        with nodes[0].daemon.cond:
            nodes[0].daemon.cond.wait(min(.1, max(0, deadline - time.monotonic())))
    raise Failure(f'{description} timed out: {last}')


def cpu_seconds(pid):
    if sys.platform.startswith('linux'):
        # comm may contain spaces or parentheses; fields after the last ')'
        # begin at stat field 3 (state), so utime/stime are offsets 11/12.
        fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')
    text = subprocess.check_output(['ps', '-p', str(pid), '-o', 'time='], text=True).strip()
    days = 0
    if '-' in text:
        day, text = text.split('-', 1)
        days = int(day)
    parts = [float(x) for x in text.split(':')]
    result = 0.0
    for part in parts:
        result = result * 60 + part
    return result + days * 86400


def schedstat(pid):
    """{tid: (comm, run_ns, run_delay_ns, timeslices)} of a Linux process's
    threads, or None elsewhere. A thread may exit while it is read."""
    if not sys.platform.startswith('linux'):
        return None
    threads = {}
    try:
        tasks = list(Path(f'/proc/{pid}/task').iterdir())
    except OSError:
        return None
    for task in tasks:
        try:
            run, delay, slices = (int(x) for x in (task / 'schedstat').read_text().split()[:3])
            comm = (task / 'comm').read_text().strip()
        except (OSError, ValueError):
            continue
        threads[int(task.name)] = (comm, run, delay, slices)
    return threads


def schedstat_delta(before, after):
    """Run delay (time runnable but not running) accrued between two
    schedstat() snapshots: the process total, its worst thread, and every
    thread, worst first. A thread born in between counts from zero."""
    if before is None or after is None:
        return None
    threads = []
    for tid, (comm, run, delay, slices) in after.items():
        _, run0, delay0, slices0 = before.get(tid, (comm, 0, 0, 0))
        threads.append({'tid': tid, 'comm': comm, 'run_ms': (run - run0) / 1e6,
                        'delay_ms': (delay - delay0) / 1e6, 'timeslices': slices - slices0})
    threads.sort(key=lambda t: -t['delay_ms'])
    return {'delay_ms': sum(t['delay_ms'] for t in threads),
            'max_thread_delay_ms': threads[0]['delay_ms'] if threads else 0.0, 'threads': threads}


# Receiver headroom of one native flow in whole 1200-byte datagrams: client
# socket + flow queue + feeder batch (wave 30 design 4.3, probe P1).
FLOW_HEADROOM = {'darwin': 86, 'linux': 89}


def stall_exposure(row, rate_mbps):
    """The client's longest read gap against H/lambda, the time one flow's
    headroom lasts at the offered rate. A paced row whose gap exceeded it is
    client-stall-exposed: its loss still counts, tallied apart."""
    gap = row.get('max_read_gap_us')
    if gap is None:
        return None
    exposure = {'max_read_gap_us': gap, 'read_gaps_over_1ms': row.get('read_gaps_over_1ms')}
    headroom = FLOW_HEADROOM.get('linux' if sys.platform.startswith('linux') else sys.platform)
    if rate_mbps and headroom:
        threshold = headroom / (rate_mbps * 1e6 / (1200 * 8)) * 1e6
        exposure.update(headroom_datagrams=headroom, threshold_us=threshold,
                        client_stall_exposed=gap > threshold)
    return exposure


def placement_summary(stats):
    """Per role, from one sched_stats window: runs, share of runs on the
    role's busiest worker, share started on the dispatcher's current worker,
    migrations and longest quantum. Collapse (wave 30 design 4.1): ingress and
    delivery share the dispatcher's worker for >= 90% of their runs. Only
    datapath roles that carried traffic count: at least 100 runs and 1% of
    the dispatcher's (a sender's udp-rx sees only acknowledgements, a
    receiver's native-read nothing)."""
    if not stats:
        return None
    roles = {}
    for role in stats['roles']:
        runs = role['runs']
        if not runs:
            continue
        roles[role['role']] = {
            'fibers': role['fibers'], 'runs': runs, 'migrations': role['migrations'],
            'busiest_worker_share': max(role['on_worker'] or [0]) / runs,
            'with_dispatch_share': (role['with'].get('dispatch', 0) / runs
                                    if role['role'] != 'dispatch' else None),
            'max_quantum_ms': role['max_quantum_ns'] / 1e6, 'run_ms': role['run_ns'] / 1e6}
    floor = max(100, roles['dispatch']['runs'] / 100) if 'dispatch' in roles else None
    considered = [r for r in ('udp-rx', 'native-read', 'native-rx', 'native-feed')
                  if floor is not None and r in roles and roles[r]['runs'] >= floor]
    return {'roles': roles, 'considered': considered,
            'collapsed': bool(considered) and min(roles[r]['with_dispatch_share'] for r in considered) >= .9}


def run_driver(command, pids, timeout, on_marker=None):
    """Read CPU boundary events without polling; retain a bounded child timeout.
    on_marker(name, driver_pid), if given, runs at each marker after the CPU
    sample and before the driver is acknowledged."""
    boundaries, errors, stderr = [], [], []
    with tempfile.TemporaryFile(mode='w+t') as output:
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=subprocess.PIPE,
                              text=True, env=dict(os.environ, FIPSD_PERF_CPU_MARKERS='1')) as driver:
            def read_markers():
                try:
                    for line in driver.stderr:
                        if line.startswith('FIPSD_PERF_TRAFFIC_'):
                            expected = ('START', 'END')
                            if (len(boundaries) >= 2
                                    or line.strip() != 'FIPSD_PERF_TRAFFIC_' + expected[len(boundaries)]):
                                raise Failure(f'unexpected driver CPU marker: {line.strip()}')
                            boundaries.append([cpu_seconds(pid) for pid in pids])
                            if on_marker:
                                on_marker(expected[len(boundaries) - 1], driver.pid)
                            driver.stdin.write('\n')
                            driver.stdin.flush()
                        else:
                            stderr.append(line)
                except BaseException as error:
                    errors.append(error)
                    driver.kill()

            reader = threading.Thread(target=read_markers)
            reader.start()
            try:
                driver.wait(timeout=timeout)
            finally:
                if driver.poll() is None:
                    driver.kill()
                    driver.wait()
                reader.join()
            output.seek(0)
            stdout = output.read()
            if errors:
                raise errors[0]
            if driver.returncode:
                raise subprocess.CalledProcessError(driver.returncode, command, stdout, ''.join(stderr))
            if len(boundaries) != 2:
                raise Failure('driver did not provide both CPU window markers')
    return stdout, boundaries[0], boundaries[1]


def sustainable_search(probe, args):
    """Bracket then bisect; each result retains its actual offer/delivery."""
    probes = []
    best = None

    def test(rate):
        nonlocal best
        row = probe(rate)
        row['rate_achieved'] = abs(row['offered_mbps'] / rate - 1) <= .02
        row['sustainable'] = row['rate_achieved'] and row['loss_fraction'] < args.loss_threshold
        probes.append(row)
        print(f"  target={rate:.2f} offered={row['offered_mbps']:.2f} "
              f"delivered={row['throughput_mbps']:.2f} Mbps loss={row['loss_fraction']:.3%} "
              f"{'pass' if row['sustainable'] else 'fail'}", file=sys.stderr, flush=True)
        if row['sustainable']:
            best = row
        return row['sustainable']

    low, high = 0.0, min(100.0, args.paced_max_mbps)
    if test(high):
        low = high
        while high < args.paced_max_mbps:
            high = min(high * 2, args.paced_max_mbps)
            if not test(high):
                break
            low = high
    else:
        while high > 1:
            rate = max(1.0, high / 2)
            if test(rate):
                low = rate
                break
            high = rate
    while low and high - low > low * args.paced_resolution:
        rate = (low + high) / 2
        if test(rate):
            low = rate
        else:
            high = rate
    # Null is an explicit failed search, never a fabricated zero-loss rate.
    result = dict(best or probes[-1])
    result.update(sustainable_mbps=best['offered_mbps'] if best else None,
                  sustainable_loss=best['loss_fraction'] if best else None,
                  search_ceiling_reached=bool(best and low == args.paced_max_mbps),
                  probes=probes)
    return result


def metric_counters(node):
    """Flattened numeric show_metrics leaves ('native.drop_flow_queue_full': n),
    or None when the daemon does not answer show_metrics."""
    try:
        data = node.query('show_metrics')
    except (ControlError, OSError, ValueError):
        return None
    flat = {}

    def walk(prefix, value):
        if isinstance(value, dict):
            for key, child in value.items():
                walk(f'{prefix}.{key}' if prefix else key, child)
        elif isinstance(value, (int, float)) and not isinstance(value, bool):
            flat[prefix] = value
    walk('', data)
    return flat


def counter_delta(before, after):
    """Non-zero changes of the native.* counters across one probe."""
    if before is None or after is None:
        return None
    return {key: after[key] - before.get(key, 0) for key in sorted(after)
            if key.startswith('native.') and after[key] != before.get(key, 0)}


def run_pair(args, roles, root):
    env = dict(os.environ, FIPSD_WORKERS='2', TOKIO_WORKER_THREADS='2', NO_COLOR='1')
    if getattr(args, 'sched_stats', False):
        env.update(GOF_SCHED_STATS='1')
    nodes, apis, ports = [], [], []
    result = None
    failure = None
    lifetime = []
    warm_flow = None
    try:
        for i, role in enumerate(roles):
            ctl, api = root / f'{i}.sock', root / f'{i}a.sock'
            if len(os.fsencode(api)) >= 100:
                raise Failure(f'Unix socket path too long; use a shorter --work-dir: {api}')
            port = reserve_port(socket.AF_INET)
            while port in ports:
                port = reserve_port(socket.AF_INET)
            config = root / f'{i}.yaml'
            secret = str(i + 1) * 64
            identity = 'persistent: true'
            if role == 'c' and getattr(args, 'legacy_c_identity', False):
                # Only the immutable reference uses inline fixture keys.
                config.touch(mode=0o600, exist_ok=False)
                identity += f", nsec: '{secret}'"
            else:
                config = fixture_key_config(config, secret)
            config.write_text(f"""node:
  identity: {{{identity}}}
  control: {{enabled: true, socket_path: '{ctl}'}}
  native_api: {{enabled: true, socket_path: '{api}'}}
  rekey: {{after_secs: 3600}}
tun: {{enabled: false}}
dns: {{enabled: false}}
transports:
  udp: {{bind_addr: '127.0.0.1:{port}'}}
""")
            daemon = Daemon(f'{role}{i}', [args.fipsd if role == 'c' else args.rust, '-c', str(config)], env, root)
            nodes.append(Node(f'{role}{i}', daemon, ctl)); apis.append(api); ports.append(port)
            daemon.await_log('fipsd running' if role == 'c' else 'control socket listening', time.monotonic() + 45)
            if role == 'c':
                daemon.await_log('native api socket listening', time.monotonic() + 45)
        for node in nodes:
            node.npub = wait(nodes, 'identity', lambda: node.query('show_status'))['npub']
        nodes[0].deadline = None
        nodes[0].query('connect', {'npub': nodes[1].npub, 'address': f'127.0.0.1:{ports[1]}', 'transport': 'udp'})

        def linked():
            for node, role in zip(nodes, roles):
                links = node.query('show_links')['links']
                peers = node.query('show_peers')['peers']
                if len(links) != 1 or len(peers) != 1 or links[0]['state'] != ('active' if role == 'c' else 'connected'):
                    return False
            trees = [node.query('show_tree') for node in nodes]
            return (trees[0]['root'] == trees[1]['root'] and all(t['peer_tree_count'] == 1 for t in trees)
                    and all(len(filters) == 1 and filters[0].get('has_filter')
                            for filters in [node.query('show_bloom')['peer_filters'] for node in nodes]))

        wait(nodes, 'IK/tree/bloom', linked)
        nodes[0].deadline = None
        warm_flow = NativeFlow(apis[0], nodes[1].npub, 4243)
        warm_flow.send(b'perf XK setup')

        def established():
            for i, node in enumerate(nodes):
                sessions = node.query('show_sessions')['sessions']
                if len(sessions) != 1:
                    return False
                s = sessions[0]
                if s['state'] != 'established' or s.get('identity') != 'proven':
                    return False
                if s['npub'] != nodes[1 - i].npub or s['is_initiator'] != (i == 0):
                    raise Failure(f'wrong XK peer/role: {s}')
            return True

        wait(nodes, 'proven XK', established)
        captures = []
        if getattr(args, 'fipsctl', None):
            for i, node in enumerate(nodes):
                directory = args.profile_dir / root.name / str(i)
                command = [args.fipsctl, '--socket', str(root / f'{i}.sock'), 'profile', 'tick']
                armed = time.monotonic()  # the capture starts after this
                on = subprocess.run([*command, 'on', '--dir', str(directory)],
                                    text=True, capture_output=True, check=True, timeout=10)
                captures.append((command, json.loads(on.stdout), armed))
        probe_index = 0

        def probe(rate=None):
            nonlocal probe_index
            probe_index += 1
            counters_before = [metric_counters(node) for node in nodes]
            before = [cpu_seconds(node.daemon.proc.pid) for node in nodes]
            start = time.monotonic()
            seconds = args.paced_seconds if rate is not None else args.seconds
            command = [args.native_tool, str(apis[0]), str(apis[1]), nodes[1].npub,
                       str(seconds), str(args.latency_samples)]
            if rate is not None:
                # Native listener teardown is asynchronous. A distinct port
                # isolates each probe without restarting either daemon.
                command.extend((str(rate), str(4243 + probe_index)))
            pids = [node.daemon.proc.pid for node in nodes]
            marks = {}

            def on_marker(name, driver_pid):
                # Run delay of both daemons and the driver at each marker; the
                # scheduler statistics window opens at START, read at END.
                marks[name] = [schedstat(pid) for pid in pids + [driver_pid]]
                if getattr(args, 'sched_stats', False):
                    marks[name + '_sched'] = [node.query('sched_stats', {'reset': name == 'START'})
                                              if role == 'c' else None for node, role in zip(nodes, roles)]

            stdout, traffic_before, traffic_after = run_driver(
                command, pids, timeout=seconds + 120, on_marker=on_marker)
            elapsed = time.monotonic() - start
            after = [cpu_seconds(node.daemon.proc.pid) for node in nodes]
            row = json.loads(stdout)
            row['traffic_wall_s'] = elapsed
            row['stall'] = stall_exposure(row, rate)
            row['stall_run_delay'] = None
            if 'START' in marks and 'END' in marks and sys.platform.startswith('linux'):
                row['stall_run_delay'] = [dict(process=label, **(schedstat_delta(b, a) or {}))
                                          for label, b, a in zip(list(roles) + ['driver'],
                                                                 marks['START'], marks['END'])]
            if 'END_sched' in marks:
                row['sched_stats'] = marks['END_sched']
                row['placement'] = [placement_summary(stats) for stats in marks['END_sched']]
            # The probe's native counter changes per daemon (sender first):
            # where its losses were counted, e.g. native.drop_flow_queue_full.
            row['native_counters'] = [counter_delta(b, metric_counters(node))
                                      for b, node in zip(counters_before, nodes)]
            row['cpu'] = [{'role': role, 'traffic_s': max(0, end - begin),
                           'traffic_percent_one_core': 100 * max(0, end - begin) / elapsed,
                           'traffic_cpu_s': max(0, traffic_end - traffic_begin),
                           'us_per_delivered_datagram': (max(0, traffic_end - traffic_begin) * 1e6 / row['received']
                                                         if row['received'] else None),
                           'us_per_delivered_datagram_run': (max(0, end - begin) * 1e6 / row['received']
                                                             if row['received'] else None)}
                          for role, begin, end, traffic_begin, traffic_end in
                          zip(roles, before, after, traffic_before, traffic_after)]
            return row

        if getattr(args, 'paced_rate', None) is not None:
            result = probe(args.paced_rate)
            result['paced_rate_mbps'] = args.paced_rate
        else:
            result = sustainable_search(probe, args) if getattr(args, 'paced', False) else probe()
        if captures:
            result['tick_profiles'] = []
            result['pipeline_reports'] = [[line[line.index('[pipe '):] for line in node.daemon.text().splitlines()
                                           if '[pipe ' in line] for node in nodes]
            for command, on, armed in captures:
                status = subprocess.run([*command, 'status'], text=True, capture_output=True,
                                        check=True, timeout=10)
                off = subprocess.run([*command, 'off'], text=True, capture_output=True,
                                     check=True, timeout=10)
                # An upper bound on how long the capture ran: it ended before `off` returned.
                result['tick_profiles'].append({'on': on, 'status': json.loads(status.stdout),
                                                'off': json.loads(off.stdout),
                                                'window_s': time.monotonic() - armed})
        result['pairing'] = '-'.join(roles)
    except BaseException as error:
        if isinstance(error, subprocess.CalledProcessError):
            print(error.stdout, error.stderr, file=sys.stderr)
        failure = error
    finally:
        if warm_flow:
            warm_flow.close()
        for i, node in enumerate(nodes):
            before = resource.getrusage(resource.RUSAGE_CHILDREN)
            rc = node.daemon.stop(10)
            after = resource.getrusage(resource.RUSAGE_CHILDREN)
            lifetime.append({'role': roles[i], 'user_s': after.ru_utime - before.ru_utime,
                             'system_s': after.ru_stime - before.ru_stime})
            (root / f'{node.name}.log').write_text(node.daemon.text())
            if rc != 0 or node.daemon.forced or node.daemon.sanitizer_report():
                failure = failure or Failure(f'{node.name}: shutdown rc={rc}, forced={node.daemon.forced}')
        if failure:
            for node in nodes:
                print(f'--- {node.name} ---\n{node.daemon.text()}', file=sys.stderr)
            raise failure
    result['lifetime_cpu'] = lifetime
    return result


# One kernel sched_wakeup in `perf script --ns` output: timestamp, target comm, target pid.
# perf script prints the tracepoint as 'comm=X pid=N prio=P target_cpu=C'
# (older libtraceevent) or 'X:N [P] CPU:C' (perf 6.x/7.x).
WAKEUP = re.compile(r'\s(\d+)\.(\d{9}):\s+sched:sched_wakeup:\s+(?:.*?comm=(\S+) pid=(\d+)|(\S+):(\d+) \[)')


def wakeup_events(script, tids):
    """(monotonic ns, tid) of every wakeup targeting one of tids."""
    events = []
    for line in script.splitlines():
        match = WAKEUP.search(line)
        tid = match and int(match.group(4) or match.group(6))
        if tid in tids:
            events.append((int(match.group(1)) * 1000000000 + int(match.group(2)), tid))
    return sorted(events)


def bracket(windows, events, tids):
    """Kernel wakes of the libgo threads inside each send->read window (wave 27's
    method): per readiness, per thread, the per-window histogram, and the wakes
    no window holds (startup, teardown, the spacing sleeps)."""
    starts = [window[0] for window in windows]
    counts = [0] * len(windows)
    by_thread = {comm: 0 for comm in tids.values()}
    outside = 0
    for ts, tid in events:
        i = bisect.bisect_right(starts, ts) - 1
        if i >= 0 and ts <= windows[i][1]:
            counts[i] += 1
            by_thread[tids[tid]] += 1
        else:
            outside += 1
    histogram = {}
    for n in counts:
        histogram[str(n)] = histogram.get(str(n), 0) + 1
    return {'windows': len(windows), 'wakes_in_windows': sum(counts),
            'wakes_per_readiness': sum(counts) / len(windows) if windows else None,
            'by_thread': by_thread, 'wakes_per_window_histogram': histogram, 'unbracketed_wakes': outside}


def counter_bracket(run):
    """libgo's own wake counters over the probe's windows: kernel->poller wakes
    (poller returns) plus condvar signals to workers, plus, with GOF_POLL=worker,
    kernel->worker wakes (idle waits that ended on readiness), per readiness."""
    stats = run.get('sched_stats')
    if not stats:
        return None
    wakes = stats['wakes']
    signals = sum(value for key, value in wakes.items() if key.startswith('sig_'))
    owned = wakes.get('idle_io', 0)
    return {'readiness': run['rounds'], 'poll_returns': wakes['poll_returns'], 'worker_signals': signals,
            'owned_idle_wakes': owned,
            'thread_wakes_per_readiness': (wakes['poll_returns'] + signals + owned) / run['rounds'],
            'wakes': wakes}


def wake_bracket(args):
    """Idle wake-bracket: libgo's bench_wake_bracket probe, its own counters
    everywhere, and on Linux the kernel's sched_wakeup events of its poller and
    worker bracketed by each send->read window (needs passwordless sudo perf)."""
    command = [args.wake_bracket, str(args.wake_rounds), str(args.wake_spacing_ms)]
    timeout = 60 + args.wake_rounds * (args.wake_spacing_ms + 50) / 1000
    result = {'schema': 1, 'machine': {'system': platform.system(), 'release': platform.release(),
              'arch': platform.machine(), 'cpus': os.cpu_count()}, 'probe': command}
    run = json.loads(subprocess.run(command, env=dict(os.environ, GOF_SCHED_STATS='1'), capture_output=True,
                                    text=True, check=True, timeout=timeout).stdout)
    if run['reads'] != args.wake_rounds or run['parks'] < args.wake_rounds:
        raise Failure(f'wake probe did not complete its rounds: {run["parks"]} parks, {run["reads"]} reads')
    result['counters'] = counter_bracket(run)
    if sys.platform.startswith('linux'):
        with tempfile.TemporaryDirectory(prefix='wb', dir=args.work_dir) as tmp:
            data = Path(tmp) / 'bracket.data'
            # sudo drops the environment: the traced probe runs with statistics
            # off, and gets the libgo mode variables (GOF_POLL, GOF_IDLE_WAIT) back.
            mode = [f'{k}={v}' for k, v in sorted(os.environ.items()) if k in ('GOF_POLL', 'GOF_IDLE_WAIT')]
            traced = subprocess.run(['sudo', '-n', 'perf', 'record', '-q', '-a', '--clockid', 'mono',
                                     '-e', 'sched:sched_wakeup', '--filter', 'comm == "gof-poll0" || comm == "gof-w0"',
                                     '-o', str(data), '--', 'env', *mode, *command],
                                    capture_output=True, text=True, check=True, timeout=timeout)
            traced = json.loads(traced.stdout)
            script = subprocess.run(['sudo', '-n', 'perf', 'script', '--ns', '-i', str(data)],
                                    capture_output=True, text=True, check=True, timeout=300).stdout
        tids = {t['tid']: t['comm'] for t in traced['threads'] if t['comm'] in ('gof-poll0', 'gof-w0')}
        # GOF_POLL=worker runs no poller thread; the worker must always be there.
        if 'gof-w0' not in tids.values() or (os.environ.get('GOF_POLL') != 'worker' and len(tids) != 2):
            raise Failure(f'probe threads not found: {traced["threads"]}')
        result['kernel'] = bracket(traced['windows'], wakeup_events(script, tids), tids)
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--fipsd')
    p.add_argument('--legacy-c-identity', action='store_true',
                   help='use inline fixture keys for the pre-key-file C reference only')
    p.add_argument('--fipsctl', help='Capture each node with a profiling-enabled fipsctl')
    p.add_argument('--profile-dir', type=Path, help='Capture sink (non-root; root uses /var/log/fips)')
    p.add_argument('--rust', default=os.environ.get('FIPSD_UDP_INTEROP_RUST_BINARY', ''))
    p.add_argument('--native-tool')
    p.add_argument('--sched-stats', action='store_true',
                   help='untimed placement trace: daemons run with GOF_SCHED_STATS=1, read at the traffic markers')
    p.add_argument('--wake-bracket', metavar='PROBE', help="run libgo's gof_bench_wake_bracket instead of a pair")
    p.add_argument('--wake-rounds', type=int, default=200)
    p.add_argument('--wake-spacing-ms', type=int, default=8)
    mode = p.add_mutually_exclusive_group()
    mode.add_argument('--paced', action='store_true', help='report-only sustainable offered-rate search')
    mode.add_argument('--paced-rate', type=float, metavar='MBPS', help='one fixed-rate probe per pairing')
    p.add_argument('--paced-seconds', type=float, default=3)
    p.add_argument('--loss-threshold', type=float, default=.01, help='fraction, strict upper bound')
    p.add_argument('--paced-resolution', type=float, default=.02, help='relative bracket width')
    p.add_argument('--paced-max-mbps', type=float, default=3200, help='search ceiling in payload Mbit/s')
    p.add_argument('--seconds', type=float, default=5)
    p.add_argument('--latency-samples', type=int, default=1000)
    p.add_argument('--runs', type=int, default=3)
    p.add_argument('--work-dir', type=Path, default=Path(__file__).resolve().parents[2] / 'build-perf-tmp')
    p.add_argument('--output', type=Path)
    p.add_argument('--pairs', default='c-c,rust-rust,c-rust',
                   help='comma-separated sender-receiver pairings, in rotation order (default: all three)')
    args = p.parse_args()
    if args.wake_bracket:
        if not 1 <= args.wake_rounds <= 100000 or not 0 <= args.wake_spacing_ms <= 1000:
            p.error('wake-rounds=1..100000, wake-spacing-ms=0..1000 required')
        args.wake_bracket = str(Path(args.wake_bracket).resolve(strict=True))
        args.work_dir.mkdir(parents=True, exist_ok=True)
        text = json.dumps(wake_bracket(args), indent=2, allow_nan=False) + '\n'
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(text)
        else:
            print(text, end='')
        return 0
    if not args.fipsd or not args.native_tool:
        p.error('--fipsd and --native-tool are required (or --wake-bracket)')
    known = ('c-c', 'rust-rust', 'c-rust')
    selected = [pair.strip() for pair in args.pairs.split(',') if pair.strip()]
    if not selected or any(pair not in known for pair in selected) or len(set(selected)) != len(selected):
        p.error(f'--pairs takes distinct pairings out of {",".join(known)}')
    if not args.rust or not Path(args.rust).is_file():
        print('SKIP: supply the pinned Rust fips binary via --rust', file=sys.stderr)
        return 77
    if not .1 <= args.seconds <= 3600 or not 100 <= args.latency_samples <= 100000 or args.runs < 1:
        p.error('seconds=.1..3600, latency-samples=100..100000, runs>=1 required')
    if not (.1 <= args.paced_seconds <= 3600 and 0 < args.loss_threshold < 1
            and .001 <= args.paced_resolution <= .5 and 1 <= args.paced_max_mbps <= 100000):
        p.error('invalid paced duration, loss fraction, resolution or ceiling')
    if args.paced_rate is not None and not 0 < args.paced_rate <= 100000:
        p.error('--paced-rate must be positive and <=100000 Mbit/s')
    if (args.paced or args.paced_rate is not None) and args.fipsctl:
        p.error('profile captures require unpaced mode (one measurement per capture)')
    for key in ('fipsd', 'rust', 'native_tool'):
        setattr(args, key, str(Path(getattr(args, key)).resolve(strict=True)))
    if args.fipsctl and not args.profile_dir:
        p.error('--fipsctl requires --profile-dir')
    args.work_dir.mkdir(parents=True, exist_ok=True)
    output = {'schema': 1, 'machine': {'system': platform.system(), 'release': platform.release(),
              'arch': platform.machine(), 'cpus': os.cpu_count()}, 'seconds': args.seconds, 'runs': []}
    if args.paced or args.paced_rate is not None:
        output['paced'] = {key: getattr(args, key) for key in
                           ('paced_seconds', 'loss_threshold', 'paced_resolution', 'paced_max_mbps', 'paced_rate')}
    for run in range(args.runs):
        rows = []
        # Rotate pair ordering across runs, without parallel measurements.
        pairs = [tuple(pair.split('-')) for pair in selected]
        for roles in pairs[run % len(pairs):] + pairs[:run % len(pairs)]:
            print(f'run {run + 1}: {roles}', file=sys.stderr, flush=True)
            with tempfile.TemporaryDirectory(prefix='p', dir=args.work_dir) as tmp:
                rows.append(run_pair(args, roles, Path(tmp)))
        output['runs'].append(rows)
    text = json.dumps(output, indent=2, allow_nan=False) + '\n'
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(text)
    else:
        print(text, end='')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (Failure, OSError, subprocess.SubprocessError, ValueError) as error:
        print(f'FAIL: {error}', file=sys.stderr)
        sys.exit(1)
