#!/usr/bin/env python3
"""Unit tests for perf_matrix.py's ordering and summary arithmetic."""
import unittest

from perf_matrix import metrics, schedule, summarize


class ScheduleTest(unittest.TestCase):
    def test_rounds_alternate_variant_and_cell_order(self):
        order = schedule(2, ['fixed100', 'search'], ['base', 'cand'])
        self.assertEqual(order, [(1, 'fixed100', 'base'), (1, 'fixed100', 'cand'),
                                 (1, 'search', 'base'), (1, 'search', 'cand'),
                                 (2, 'search', 'cand'), (2, 'search', 'base'),
                                 (2, 'fixed100', 'cand'), (2, 'fixed100', 'base')])


class SummaryTest(unittest.TestCase):
    @staticmethod
    def run_metrics(send, recv, loss=0.0, gap=100.0):
        return metrics({'cpu': [{'us_per_delivered_datagram': send}, {'us_per_delivered_datagram': recv}],
                        'loss_fraction': loss, 'throughput_mbps': 100.0,
                        'loaded_one_way': {'p99_us': 200.0},
                        'stall': {'max_read_gap_us': gap, 'client_stall_exposed': gap > 1000}})

    def test_pooled_medians_and_paired_deltas(self):
        results = {(1, 'fixed100', 'base'): self.run_metrics(40, 36),
                   (1, 'fixed100', 'cand'): self.run_metrics(41, 36, .002, 2000),
                   (2, 'fixed100', 'cand'): self.run_metrics(38, 35),
                   (2, 'fixed100', 'base'): self.run_metrics(38, 37),
                   (3, 'fixed100', 'base'): self.run_metrics(42, 40)}  # unpaired
        cell = summarize(results, ['base', 'cand'])['fixed100']
        self.assertEqual(cell['base']['runs'], 3)
        self.assertEqual(cell['base']['median_send_us'], 40)
        self.assertEqual(cell['cand']['median_send_us'], 39.5)
        self.assertEqual(cell['paired_delta_send_us'], [1, 0])
        self.assertEqual(cell['paired_delta_recv_us'], [0, -2])
        self.assertAlmostEqual(cell['pooled_change_send_us'], 39.5 / 40 - 1)
        self.assertEqual(cell['cand']['worst_loss'], .002)
        self.assertEqual(cell['cand']['runs_over_0.1pct_loss'], 1)
        self.assertEqual(cell['cand']['stall_exposed_runs'], 1)
        self.assertEqual(cell['base']['median_loaded_p99_us'], 200.0)


if __name__ == '__main__':
    unittest.main()
