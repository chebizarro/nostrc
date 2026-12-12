#!/usr/bin/env python3
"""Replay one shard of vectors/settle-world/settle-world.jsonl.gz through fips_diff_settle.

The fixture is the pinned upstream settlement worlds captured by
tools/fips-vectors/scripts/capture-settle-worlds.sh (see SETTLE.md). This
checks the header and record counts, assigns whole table groups to shards by
weight (largest first, to the least loaded shard, ties to the lowest) and model
records by position, streams the shard to `fips_diff_settle --world`, and
requires the runner to report exactly the records it was sent.
A table group is a whole test's table rows or a part of them cut where no
table is live.
"""
import argparse, gzip, json, re, subprocess, sys

PIN = '6e44e88b7f89cceea36f8c02e9b4d1baa1882801'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--runner', required=True)
    ap.add_argument('--vectors', required=True)
    ap.add_argument('--shard', default='1/1')
    ap.add_argument('--self-test', action='store_true')
    args = ap.parse_args()
    if args.self_test:
        return self_test(args)
    k, n = (int(x) for x in args.shard.split('/'))
    if not 1 <= k <= n:
        sys.exit('bad --shard')
    def records():
        with gzip.open(args.vectors, 'rt', encoding='ascii') as f:
            for number, line in enumerate(f):
                line = line.rstrip('\n')
                if number == 0:
                    yield None, line
                    continue
                kind = re.match(r'.*?"k":"([a-z]+)"', line)
                yield (json.loads(line)['k'] if kind is None else kind.group(1)), line

    # Pass 1: the header, the table groups' sizes and the model records' kinds.
    sizes, kinds, header = [], [], None
    for kind, line in records():
        if kind is None:
            header = json.loads(line)
        elif kind == 'test':
            sizes.append(0)
        elif kind == 't':
            assert sizes, 'a table row outside a test'
            sizes[-1] += 1
        else:
            assert kind in ('n', 'm'), kind
            kinds.append(kind)
    assert header['schema_version'] == 1 and header['family'] == 'settle-world'
    assert header['pin'] == PIN and header['generator'] == 'capture-settle-worlds'
    rows = sum(sizes)
    assert rows == header['table_rows'], (rows, header['table_rows'])
    assert len(kinds) == header['model_records']
    assert kinds.count('n') == header['model_news']
    assert len(sizes) == header['table_groups']
    load, mine = [0] * n, set()
    for i, size in sorted(enumerate(sizes), key=lambda x: (-x[1], x[0])):
        s = min(range(n), key=lambda j: (load[j], j))
        load[s] += size + 1
        if s == k - 1:
            mine.add(i)
    my_rows = sum(sizes[i] for i in mine)
    my_news = sum(1 for i, kd in enumerate(kinds) if i % n == k - 1 and kd == 'n')
    my_steps = sum(1 for i, kd in enumerate(kinds) if i % n == k - 1 and kd == 'm')

    # Pass 2: stream this shard's records.
    proc = subprocess.Popen([args.runner, '--world'], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    group, model = -1, -1
    try:
        for kind, line in records():
            if kind == 'test':
                group += 1
            if kind in ('n', 'm'):
                model += 1
            send = (kind is None or (kind in ('test', 't') and group in mine)
                    or (kind in ('n', 'm') and model % n == k - 1))
            if send:
                proc.stdin.write(line.encode() + b'\n')
        proc.stdin.close()
    except BrokenPipeError:
        pass
    out = proc.stdout.read().decode()
    proc.wait()
    sys.stdout.write(out)
    if proc.returncode:
        sys.exit(f'settle-world shard {k}/{n}: runner failed ({proc.returncode})')
    want = (f'settle-world: {len(mine)} table groups, {my_rows} table rows, {my_news} judges built, '
            f'{my_steps} model transitions, 0 skipped, 0 failed')
    if want not in out:
        sys.exit(f'settle-world shard {k}/{n}: expected "{want}"')
    print(f'settle-world shard {k}/{n}: of {len(sizes)} table groups ({rows} rows) and '
          f'{len(kinds)} model records in the fixture')


def self_test(args):
    """The runner must refuse each planted corruption of a real slice."""
    with gzip.open(args.vectors, 'rt', encoding='ascii') as f:
        header = f.readline().rstrip('\n')
        groups, models, current = [], [], None
        for line in f:
            d = json.loads(line)
            if d['k'] == 'test':
                current = [d]
                groups.append(current)
            elif d['k'] == 't':
                current.append(d)
            elif len(models) < 40:
                models.append(d)
            if len(models) >= 40 and len(groups) > 3:
                break
    group = min(groups, key=len)
    news = [m for m in models if m['k'] == 'n'][:1]
    steps = [m for m in models if m['k'] == 'm'][:8]
    base = [json.loads(header)] + group + news + steps

    def run(records):
        text = '\n'.join(json.dumps(r, separators=(',', ':'), sort_keys=True) for r in records) + '\n'
        return subprocess.run([args.runner, '--world'], input=text.encode(),
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode

    def edited(index, f):
        out = json.loads(json.dumps(base))
        f(out[index])
        return out

    assert run(base) == 0, 'the unmodified slice must pass'
    stepped = next(i for i, r in enumerate(base) if r.get('k') == 't' and r.get('h'))
    with_out = next(i for i, r in enumerate(base) if r.get('k') == 't' and r.get('out'))
    first_m = next(i for i, r in enumerate(base) if r.get('k') == 'm')
    first_n = next(i for i, r in enumerate(base) if r.get('k') == 'n')
    cases = {
        'wrong pin': edited(0, lambda r: r.update(pin='0' * 40)),
        'wrong family': edited(0, lambda r: r.update(family='settle')),
        'table state digest': edited(stepped, lambda r: r.update(h='0' * 32)),
        'table outputs': edited(with_out, lambda r: r.update(out=[])),
        'table group short': base[:stepped] + base[stepped + 1:],
        'judge digest': edited(first_n, lambda r: r.update(h='0' * 32)),
        'transition digest': edited(first_m, lambda r: r.update(h='0' * 32)),
        'transition outputs': edited(first_m, lambda r: r['out'].__setitem__(5, not r['out'][5])),
        'transition pre-state': edited(first_m, lambda r: r['pre'].update(now=r['pre']['now'] + 1)),
    }
    for name, records in cases.items():
        assert run(records) != 0, f'the runner accepted a planted {name}'
    print(f'settle-world self-test: the real slice passes; {len(cases)} planted corruptions refused')


if __name__ == '__main__':
    main()
