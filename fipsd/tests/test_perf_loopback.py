#!/usr/bin/env python3
"""Search algorithm tests; real daemon/driver smoke runs remain separate."""
import contextlib
import io
import subprocess
import sys
from unittest.mock import patch
from types import SimpleNamespace
import unittest
from perf_loopback import (ControlError, Failure, bracket, counter_bracket, counter_delta, metric_counters,
                           placement_summary, run_driver, schedstat_delta, stall_exposure, sustainable_search,
                           wakeup_events)


class SearchTest(unittest.TestCase):
    def search(self, capacity, offered_factor=1, ceiling=3200, threshold=.01):
        args = SimpleNamespace(paced_max_mbps=ceiling, paced_resolution=.02, loss_threshold=threshold)
        def probe(rate):
            loss = 0 if rate <= capacity else .01
            return dict(offered_mbps=rate * offered_factor, throughput_mbps=rate * (1 - loss),
                        loss_fraction=loss)
        with contextlib.redirect_stderr(io.StringIO()):
            return sustainable_search(probe, args)

    def test_bracket_and_resolution(self):
        for capacity in (7, 100, 650):
            result = self.search(capacity)
            self.assertLessEqual(result['sustainable_mbps'], capacity)
            self.assertGreaterEqual(result['sustainable_mbps'], capacity / 1.02)
            self.assertTrue(any(not p['sustainable'] for p in result['probes']))

    def test_strict_loss_threshold(self):
        self.assertLessEqual(self.search(100)['sustainable_mbps'], 100)
        self.assertEqual(self.search(100, threshold=.011)['sustainable_mbps'], 3200)

    def test_unachieved_offer_is_not_sustainable(self):
        self.assertIsNone(self.search(10000, offered_factor=.9)['sustainable_mbps'])

    def test_no_passing_rate_and_ceiling(self):
        self.assertIsNone(self.search(0)['sustainable_mbps'])
        result = self.search(10000, ceiling=200)
        self.assertEqual(result['sustainable_mbps'], 200)
        self.assertTrue(result['search_ceiling_reached'])


class CpuWindowTest(unittest.TestCase):
    def test_markers_are_sampled_and_acknowledged_in_order(self):
        script = """
import sys
for marker in ('START', 'END'):
    print('FIPSD_PERF_TRAFFIC_' + marker, file=sys.stderr, flush=True)
    assert sys.stdin.readline() == '\\n'
print('{}')
"""
        with patch('perf_loopback.cpu_seconds', side_effect=[1, 2, 4, 6]) as cpu:
            stdout, begin, end = run_driver([sys.executable, '-c', script], [11, 22], 5)
        self.assertEqual(stdout.strip(), '{}')
        self.assertEqual(begin, [1, 2])
        self.assertEqual(end, [4, 6])
        self.assertEqual([call.args[0] for call in cpu.call_args_list], [11, 22, 11, 22])

    def test_missing_or_out_of_order_markers_fail(self):
        for script in ("print('{}')", "import sys; print('FIPSD_PERF_TRAFFIC_END', file=sys.stderr)"):
            with self.subTest(script=script), self.assertRaises(Failure):
                run_driver([sys.executable, '-c', script], [], 5)

    def test_cpu_sampling_failure_and_child_timeout_are_propagated(self):
        script = "import sys; print('FIPSD_PERF_TRAFFIC_START', file=sys.stderr, flush=True); sys.stdin.read()"
        with patch('perf_loopback.cpu_seconds', side_effect=OSError('CPU unavailable')):
            with self.assertRaisesRegex(OSError, 'CPU unavailable'):
                run_driver([sys.executable, '-c', script], [11], 5)
        with self.assertRaises(subprocess.TimeoutExpired):
            run_driver([sys.executable, '-c', 'import sys; sys.stdin.read()'], [], .1)


class MarkerCallbackTest(unittest.TestCase):
    def test_callback_runs_at_each_marker_before_the_acknowledgement(self):
        script = """
import sys
for marker in ('START', 'END'):
    print('FIPSD_PERF_TRAFFIC_' + marker, file=sys.stderr, flush=True)
    assert sys.stdin.readline() == '\\n'
print('{}')
"""
        seen = []
        with patch('perf_loopback.cpu_seconds', return_value=0):
            run_driver([sys.executable, '-c', script], [11], 5, on_marker=lambda name, pid: seen.append((name, pid > 0)))
        self.assertEqual(seen, [('START', True), ('END', True)])


class StallExposureTest(unittest.TestCase):
    def test_run_delay_deltas(self):
        before = {1: ('fipsd', 100, 1000000, 5), 2: ('gof-w0', 0, 0, 0)}
        after = {1: ('fipsd', 200, 3000000, 9), 2: ('gof-w0', 50, 500000, 2), 3: ('gof-w1', 10, 4000000, 1)}
        delta = schedstat_delta(before, after)
        self.assertEqual([t['tid'] for t in delta['threads']], [3, 1, 2])
        self.assertAlmostEqual(delta['delay_ms'], 6.5)
        self.assertAlmostEqual(delta['max_thread_delay_ms'], 4.0)
        self.assertIsNone(schedstat_delta(None, after))

    def test_gap_against_flow_headroom(self):
        with patch('perf_loopback.sys.platform', 'linux'):
            exposed = stall_exposure({'max_read_gap_us': 2000.0, 'read_gaps_over_1ms': 1}, 500)
            quiet = stall_exposure({'max_read_gap_us': 400.0, 'read_gaps_over_1ms': 0}, 500)
        # 89 datagrams at 500 Mbit/s of 1200-byte payloads (52083.3 pps) last 1.709 ms.
        self.assertAlmostEqual(exposed['threshold_us'], 1708.8, places=1)
        self.assertTrue(exposed['client_stall_exposed'])
        self.assertFalse(quiet['client_stall_exposed'])
        self.assertNotIn('threshold_us', stall_exposure({'max_read_gap_us': 1.0}, None))
        self.assertIsNone(stall_exposure({}, 500))


class PlacementTest(unittest.TestCase):
    @staticmethod
    def role(name, runs, on_worker, with_dispatch=0):
        return {'role': name, 'fibers': 1, 'runs': runs, 'migrations': 0, 'run_ns': runs * 1000,
                'max_quantum_ns': 2000000, 'on_worker': on_worker, 'with': {'dispatch': with_dispatch}}

    def test_collapse_needs_ingress_and_delivery_on_the_dispatchers_worker(self):
        collapsed = {'roles': [self.role('(untagged)', 0, [0, 0]), self.role('dispatch', 1000, [1000, 0]),
                               self.role('udp-rx', 500, [500, 0], 480), self.role('native-rx', 400, [400, 0], 390)]}
        summary = placement_summary(collapsed)
        self.assertTrue(summary['collapsed'])
        self.assertNotIn('(untagged)', summary['roles'])
        self.assertAlmostEqual(summary['roles']['udp-rx']['with_dispatch_share'], .96)
        self.assertEqual(summary['roles']['dispatch']['max_quantum_ms'], 2.0)
        spread = {'roles': [self.role('dispatch', 1000, [1000, 0]), self.role('udp-rx', 500, [50, 450], 50)]}
        self.assertFalse(placement_summary(spread)['collapsed'])
        self.assertIsNone(placement_summary(None))

    def test_only_roles_that_carried_traffic_decide(self):
        # A sender: the client's flow reader carries the traffic; udp-rx sees
        # a few acknowledgements on the other worker and must not decide.
        sender = {'roles': [self.role('dispatch', 20000, [20000, 0]),
                            self.role('native-read', 10000, [10000, 0], 9990),
                            self.role('udp-rx', 19, [0, 19], 1)]}
        summary = placement_summary(sender)
        self.assertEqual(summary['considered'], ['native-read'])
        self.assertTrue(summary['collapsed'])
        self.assertFalse(placement_summary({'roles': [self.role('dispatch', 20000, [20000, 0])]})['collapsed'])


class WakeBracketTest(unittest.TestCase):
    SCRIPT = """\
    swapper     0 [001]   100.000000500: sched:sched_wakeup: comm=gof-poll0 pid=11 prio=120 target_cpu=002
    swapper     0 [001]   100.000000700: sched:sched_wakeup: comm=gof-w0 pid=12 prio=120 target_cpu=003
    other     999 [001]   100.000000800: sched:sched_wakeup: comm=gof-w0 pid=77 prio=120 target_cpu=003
    swapper     0 [001]   100.000002000: sched:sched_wakeup: comm=gof-poll0 pid=11 prio=120 target_cpu=002
    swapper     0 [001]   100.000002100: sched:sched_wakeup: comm=gof-w0 pid=12 prio=120 target_cpu=003
    swapper     0 [001]   100.000009000: sched:sched_wakeup: comm=gof-w0 pid=12 prio=120 target_cpu=003
"""

    def test_wakes_are_counted_inside_send_read_windows(self):
        tids = {11: 'gof-poll0', 12: 'gof-w0'}
        events = wakeup_events(self.SCRIPT, tids)
        self.assertEqual(len(events), 5)  # another process's gof-w0 is not ours
        result = bracket([[100000000400, 100000001000], [100000001900, 100000002500]], events, tids)
        self.assertEqual(result['wakes_in_windows'], 4)
        self.assertEqual(result['wakes_per_readiness'], 2.0)
        self.assertEqual(result['by_thread'], {'gof-poll0': 2, 'gof-w0': 2})
        self.assertEqual(result['wakes_per_window_histogram'], {'2': 2})
        self.assertEqual(result['unbracketed_wakes'], 1)

    def test_perf_7_tracepoint_format(self):
        script = ("         swapper       0 [003] 45996.946074386: sched:sched_wakeup: gof-poll0:11 [120] CPU:003\n"
                  "         swapper       0 [007] 45996.946154928: sched:sched_wakeup: gof-w0:12 [120] CPU:007\n"
                  "         swapper       0 [004] 45998.296003407: sched:sched_wakeup: gof_bench_wake_:13 [120] CPU:004\n")
        self.assertEqual(wakeup_events(script, {11: 'gof-poll0', 12: 'gof-w0'}),
                         [(45996946074386, 11), (45996946154928, 12)])

    def test_counters_per_readiness(self):
        run = {'rounds': 10, 'sched_stats': {'wakes': {'poll_returns': 10, 'sig_poller': 10, 'sig_all': 0,
                                                       'enq_poller': 10, 'poller_target_busy': 0}}}
        self.assertEqual(counter_bracket(run)['thread_wakes_per_readiness'], 2.0)
        self.assertIsNone(counter_bracket({'rounds': 1, 'sched_stats': None}))

    def test_counters_per_readiness_owned_poll(self):
        # GOF_POLL=worker: no poller; each readiness ends one idle wait in the worker's own set.
        run = {'rounds': 10, 'sched_stats': {'wakes': {'poll_returns': 0, 'sig_poller': 0, 'sig_all': 0,
                                                       'idle_io': 10, 'owned_events': 10}}}
        result = counter_bracket(run)
        self.assertEqual(result['thread_wakes_per_readiness'], 1.0)
        self.assertEqual(result['owned_idle_wakes'], 10)


class NativeCountersTest(unittest.TestCase):
    def test_flattened_native_deltas(self):
        node = SimpleNamespace(query=lambda command: {'native': {'drop_flow_queue_full': 7, 'flows_opened': 1},
                                                      'forwarding': {'sent': 3}, 'enabled': True})
        before = metric_counters(node)
        self.assertEqual(before, {'native.drop_flow_queue_full': 7, 'native.flows_opened': 1, 'forwarding.sent': 3})
        after = dict(before, **{'native.drop_flow_queue_full': 9, 'native.received_datagrams': 4, 'forwarding.sent': 8})
        self.assertEqual(counter_delta(before, after),
                         {'native.drop_flow_queue_full': 2, 'native.received_datagrams': 4})

    def test_unanswered_metrics_give_none(self):
        def refuse(command):
            raise ControlError('unknown command')
        self.assertIsNone(metric_counters(SimpleNamespace(query=refuse)))
        self.assertIsNone(counter_delta(None, {'native.flows_opened': 1}))


if __name__ == '__main__':
    unittest.main()
