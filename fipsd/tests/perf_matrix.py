#!/usr/bin/env python3
"""Alternating A/B matrix over perf_loopback.py C-C cells.

Each round runs every cell once per variant. Odd rounds run variant A first
in each cell, even rounds variant B, and even rounds also reverse the cell
order, so neither variant nor any cell always runs first or last. Every run
uses fresh daemons. Each run's perf_loopback JSON is kept under --out-dir
(an existing file is reused, so an interrupted matrix can resume), and a
summary with pooled medians and paired deltas is written beside them.

Take the platform's perf lock around the whole matrix (macOS: lockf
/tmp/<lock> caffeinate -ims; Linux: flock /tmp/<lock>). The script does not
take it itself.

Cells: fixed100 (8 s at 100 Mbit/s, the CPU-per-datagram point), fixed300
(8 s at 300 Mbit/s, the secondary point between the clock screen and the
overload point), fixed500 (4 s at 500 Mbit/s) and search (the report-only
sustainable-rate search).
"""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys

CELLS = {
    'fixed100': ('--paced-rate', '100', '--paced-seconds', '8'),
    'fixed300': ('--paced-rate', '300', '--paced-seconds', '8'),
    'fixed500': ('--paced-rate', '500', '--paced-seconds', '4'),
    'search': ('--paced',),
}


def schedule(rounds, cells, variants):
    """(round, cell, variant) in run order."""
    order = []
    for r in range(1, rounds + 1):
        first = list(variants) if r % 2 else list(reversed(variants))
        for cell in (cells if r % 2 else list(reversed(cells))):
            order.extend((r, cell, name) for name in first)
    return order


def row_of(data):
    return data['runs'][0][0]


def metrics(row):
    cpu = [c.get('us_per_delivered_datagram') for c in row.get('cpu', [])]
    stall = row.get('stall') or {}
    latency = row.get('loaded_one_way') or {}
    return {'send_us': cpu[0] if cpu else None, 'recv_us': cpu[1] if len(cpu) > 1 else None,
            'loss': row.get('loss_fraction'), 'throughput_mbps': row.get('throughput_mbps'),
            'loaded_p99_us': latency.get('p99_us'), 'max_read_gap_us': stall.get('max_read_gap_us'),
            'stall_exposed': stall.get('client_stall_exposed'), 'sustainable_mbps': row.get('sustainable_mbps')}


def _median(values):
    values = [v for v in values if v is not None]
    return statistics.median(values) if values else None


def summarize(results, variants):
    """results: {(round, cell, variant): metrics}. Per cell: pooled medians and
    worst values per variant, and the B-A paired deltas of CPU per datagram
    (same round, adjacent in time)."""
    summary = {}
    for cell in sorted({cell for _, cell, _ in results}):
        out = {}
        for name in variants:
            rows = [m for (r, c, v), m in sorted(results.items()) if c == cell and v == name]
            out[name] = {'runs': len(rows),
                         **{f'median_{k}': _median(m[k] for m in rows)
                            for k in ('send_us', 'recv_us', 'loss', 'throughput_mbps', 'loaded_p99_us',
                                      'max_read_gap_us', 'sustainable_mbps')},
                         'worst_loss': max((m['loss'] for m in rows if m['loss'] is not None), default=None),
                         'runs_over_0.1pct_loss': sum(1 for m in rows if (m['loss'] or 0) > .001),
                         'stall_exposed_runs': sum(1 for m in rows if m['stall_exposed'])}
        a, b = variants
        pairs = sorted({r for r, c, _ in results if c == cell
                        and (r, c, a) in results and (r, c, b) in results})
        for key in ('send_us', 'recv_us'):
            deltas = [results[(r, cell, b)][key] - results[(r, cell, a)][key] for r in pairs
                      if results[(r, cell, a)][key] is not None and results[(r, cell, b)][key] is not None]
            base = out[a][f'median_{key}']
            out[f'paired_delta_{key}'] = deltas
            out[f'median_paired_delta_{key}'] = _median(deltas)
            out[f'pooled_change_{key}'] = (out[b][f'median_{key}'] / base - 1) if base else None
        summary[cell] = out
    return summary


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--variant', action='append', required=True, metavar='NAME=FIPSD',
                   help='exactly two; the first is A (base)')
    p.add_argument('--native-tool', required=True)
    p.add_argument('--rounds', type=int, default=4)
    p.add_argument('--cells', default='fixed100,fixed500,fixed300,search')
    p.add_argument('--latency-samples', type=int, default=300)
    p.add_argument('--sched-stats', action='store_true', help='pass --sched-stats (untimed placement traces)')
    p.add_argument('--out-dir', type=Path, required=True)
    args = p.parse_args()
    variants = dict(v.split('=', 1) for v in args.variant if '=' in v)
    cells = [c.strip() for c in args.cells.split(',') if c.strip()]
    if len(variants) != 2 or len(args.variant) != 2 or args.rounds < 1:
        p.error('two distinct --variant NAME=FIPSD and rounds>=1 required')
    if not cells or any(c not in CELLS for c in cells) or len(set(cells)) != len(cells):
        p.error(f'--cells takes distinct cells out of {",".join(CELLS)}')
    harness = Path(__file__).with_name('perf_loopback.py')
    work = args.out_dir / 'work'
    work.mkdir(parents=True, exist_ok=True)
    names = list(variants)
    results = {}
    for r, cell, name in schedule(args.rounds, cells, names):
        out = args.out_dir / f'r{r:02d}-{cell}-{name}.json'
        if not out.exists():
            print(f'round {r} {cell} {name}', file=sys.stderr, flush=True)
            fipsd = str(Path(variants[name]).resolve(strict=True))
            command = [sys.executable, str(harness), '--fipsd', fipsd, '--rust', fipsd,
                       '--native-tool', args.native_tool, '--pairs', 'c-c', '--runs', '1',
                       '--latency-samples', str(args.latency_samples), '--work-dir', str(work),
                       '--output', str(out), *CELLS[cell]]
            if args.sched_stats:
                command.append('--sched-stats')
            subprocess.run(command, check=True)
        results[(r, cell, name)] = metrics(row_of(json.loads(out.read_text())))
    summary = {'variants': variants, 'rounds': args.rounds, 'cells': cells,
               'order': [list(item) for item in schedule(args.rounds, cells, names)],
               'cells_summary': summarize(results, names)}
    (args.out_dir / 'summary.json').write_text(json.dumps(summary, indent=2, allow_nan=False) + '\n')
    print(json.dumps(summary['cells_summary'], indent=2))
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, subprocess.SubprocessError, ValueError, KeyError) as error:
        print(f'FAIL: {error}', file=sys.stderr)
        sys.exit(1)
