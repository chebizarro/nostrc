#!/usr/bin/env python3
"""Kill each implemented C settlement mutation with a real invariant assertion."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import sys
try:
    import resource
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
except ImportError:
    pass

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--runner', required=True)
p.add_argument('--unit', required=True)
p.add_argument('--jobs', type=int, default=min(4, os.cpu_count() or 1),
               help='mutants run concurrently (each is its own process); results print in catalog order')
mode = p.add_mutually_exclusive_group()
mode.add_argument('--baseline-only', action='store_true',
                  help='check the catalog and both unmutated executables, then stop (the CTest fixture setup)')
mode.add_argument('--shard', metavar='K/N',
                  help='after the catalog check, sweep only catalog positions i with i %% N == K-1; '
                       'shards 1..N together cover every mutant exactly once')
a = p.parse_args()
shard = None
if a.shard:
    k, _, n = a.shard.partition('/')
    if not (k.isdigit() and n.isdigit() and 1 <= int(k) <= int(n)):
        p.error(f'--shard wants K/N with 1 <= K <= N, got {a.shard!r}')
    shard = int(k), int(n)
core = Path(__file__).resolve().parents[2]

def run(args):
    return subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          encoding='utf-8', errors='replace', timeout=15)

def positive(args):
    result = run(args)
    if result.returncode:
        sys.exit(f'baseline failed: {args}\n{result.stdout}\n{result.stderr}')
    return result.stdout

positive([sys.executable, '-I', str(Path(__file__).with_name('generate_settle_faults.py')), '--check'])
known = set(json.loads((core / 'tests/settle_fault_origins.json').read_text())['faults'])
names = positive([a.runner, '--list-faults']).splitlines()
assert names and len(set(names)) == len(names) and set(names) <= known
assert positive([a.unit, '--list-faults']).splitlines() == names
# A shard runs under the baseline fixture (FIXTURES_REQUIRED), which already
# proved both unmutated executables pass; every other mode proves it here.
if not shard:
    positive([a.runner])
    positive([a.unit])
if a.baseline_only:
    print(f'catalog checked; both unmutated baselines passed; {len(names)} mutations listed for the shards')
    sys.exit(0)
total = len(names)
if shard:
    names = names[shard[0] - 1::shard[1]]
    assert names, f'shard {a.shard} of {total} mutations is empty'
def sweep(name):
    details = []
    for label, runner in [('diff', a.runner), ('unit', a.unit)]:
        result = run([runner, '--fault', name])
        diagnostic = result.stderr
        assertion = (re.search(r'(?m)^(settle|gates|table|join|model|parity|faults|composed):\d+:', diagnostic)
                     or ('actual: ' in diagnostic and '\nexpected: ' in diagnostic)
                     or 'unchecked settle deadline' in diagnostic
                     or ('Assertion' in diagnostic and '/libfips-core/tests/' in diagnostic))
        unsafe = ('ERROR: AddressSanitizer' in diagnostic
                  or 'runtime error:' in diagnostic
                  or 'WARNING: ThreadSanitizer' in diagnostic)
        if result.returncode and assertion and not unsafe:
            return f'killed {name}: {label}', None
        details.append(f'{label}: exit={result.returncode}\n{diagnostic[-3000:]}')
    return f'SURVIVED/INVALID {name}\n' + '\n'.join(details), name

failed = []
with ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
    for line, survivor in pool.map(sweep, names):
        print(line, flush=True)
        if survivor:
            failed.append(survivor)
scope = f' (shard {shard[0]}/{shard[1]} of {total})' if shard else ''
print(f'{len(names)-len(failed)}/{len(names)} mutations killed{scope}; both unmutated baselines passed; no skipped mutations')
if failed:
    sys.exit(1)
