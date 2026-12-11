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
p.add_argument('--shard', metavar='K/N',
               help='after the catalog check and both unmutated runs, sweep only catalog positions i '
                    'with i %% N == K-1; shards 1..N together cover every mutant exactly once')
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
origins = json.loads((core / 'tests/settle_fault_origins.json').read_text())
known = set(origins['faults']) | set(origins.get('c_local', {}))
names = positive([a.runner, '--list-faults']).splitlines()
assert names and len(set(names)) == len(names) and set(names) <= known
assert positive([a.unit, '--list-faults']).splitlines() == names
# Every shard proves both unmutated executables itself, so no shard's kills
# rest on another test having run.
positive([a.runner])
positive([a.unit])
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
