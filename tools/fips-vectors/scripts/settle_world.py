#!/usr/bin/env python3
"""Build libfips-core/tests/vectors/settle-world/settle-world.jsonl.gz from two capture runs.

Called by capture-settle-worlds.sh; not a second oracle. The input files are
written by the reviewed upstream recorder patch, one per upstream test; this
only checks them, orders them and removes model records repeated across tests.
Output: deterministic gzip (mtime 0) of JSON lines. Line 1 is the header;
then each table group (a test's table rows, cut where no table is live): a
{"k":"test"} line and its rows ({"k":"t"}); then every distinct model judge built ({"k":"n"}) and every
distinct model transition ({"k":"m"}), each in the order first seen.
"""
import argparse, gzip, hashlib, io, json, re, sys
from pathlib import Path

GENERATOR_VERSION = '0.1.0'
PART = 4096


def canon(v):
    return json.dumps(v, separators=(',', ':'), sort_keys=True, ensure_ascii=True)


def tests_from_log(log):
    out = {}
    for line in log.read_text().splitlines():
        m = re.match(r'^test (proto::settle::tests::\S+) \.\.\. (ok|ignored)', line)
        if m:
            out[m.group(1)] = m.group(2)
        elif re.match(r'^test proto::settle::tests::\S+ \.\.\. ', line):
            sys.exit(f'a captured test did not pass: {line}')
    return out


def build(args):
    a, b = Path(args.a), Path(args.b)
    fa = {p.name: p.read_bytes() for p in a.iterdir()}
    fb = {p.name: p.read_bytes() for p in b.iterdir()}
    assert fa == fb, 'two fresh capture processes did not write byte-identical files'
    status = tests_from_log(Path(args.list))
    assert status and not any(t.startswith('proto::settle::tests::faults::run::') for t in status)
    patch_sha = hashlib.sha256(Path(args.patch).read_bytes()).hexdigest()
    meta = re.search(r'^(\d+) rows and (\d+) rekey rows, (\d+) tests, \d+ s$', Path(args.meta).read_text(), re.M)
    assert meta, 'the guard meta-sweep did not report its rows'
    meta = {'rows': int(meta.group(1)), 'rekey_rows': int(meta.group(2)), 'tests': int(meta.group(3))}
    docs = {}
    for name, raw in sorted(fa.items()):
        d = json.loads(raw)
        assert name == d['test'] + '.json', name
        assert d['pin'] == args.pin, f'{name}: pin {d["pin"]}'
        assert d['broken'] is None, f'{d["test"]}: {d["broken"]}'
        assert status.get(d['test']) == 'ok', f'{d["test"]} captured but did not pass'
        docs[d['test']] = d
    lines, summary = [], []
    keys, model_lines = set(), []
    table_rows = groups = 0
    for test in sorted(status):
        d = docs.get(test)
        entry = {'test': test, 'status': status[test], 'captured': d is not None}
        if d is not None:
            rows = d['tables']
            assert all(r.get('op') == ['drop'] or 'h' in r or r['op'][0] == 'new' for r in rows)
            entry.update(table_rows=len(rows), tables=sum(1 for r in rows if r['op'][0] == 'new'),
                         candidate_tables=d['candidate_tables'], model_steps=d['model_steps'],
                         model_records=len(d['models']))
            # A test's tables are independent, so its rows are cut into parts
            # of about PART rows wherever none is live, for shards to balance.
            parts, live = [[]], set()
            for r in rows:
                if r['op'][0] == 'new':
                    live.add(r['id'])
                elif r['op'] == ['drop']:
                    live.discard(r['id'])
                parts[-1].append(r)
                if not live and len(parts[-1]) >= PART:
                    parts.append([])
            parts = [part for part in parts if part]
            for number, part in enumerate(parts):
                lines.append(canon({'k': 'test', 'test': test, 'part': number, 'rows': len(part)}))
                for r in part:
                    r = dict(r); r['k'] = 't'
                    lines.append(canon(r))
            groups += len(parts)
            table_rows += len(rows)
            for m in d['models']:
                key = canon(m)
                if key not in keys:
                    keys.add(key); model_lines.append(key)
        summary.append(entry)
    news = sum(1 for l in model_lines if json.loads(l)['k'] == 'n')
    header = {'schema_version': 1, 'family': 'settle-world', 'pin': args.pin,
              'generator': 'capture-settle-worlds', 'generator_version': GENERATOR_VERSION,
              'patch_sha256': patch_sha, 'meta_sweep': meta, 'hash': 'sha256-128 of compact sorted-key JSON',
              'table_rows': table_rows, 'table_groups': groups, 'model_records': len(model_lines), 'model_news': news,
              'tests': summary}
    body = '\n'.join([canon(header)] + lines + model_lines) + '\n'
    out = io.BytesIO()
    with gzip.GzipFile(fileobj=out, mode='wb', compresslevel=9, mtime=0, filename='') as g:
        g.write(body.encode())
    Path(args.out).write_bytes(out.getvalue())
    print(f'settle-world: {len(summary)} tests ({len(docs)} captured), {table_rows} table rows, '
          f'{len(model_lines)} model records ({news} judges built); two runs byte-identical')


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest='cmd', required=True)
    b = sub.add_parser('build')
    b.add_argument('--pin', required=True)
    b.add_argument('--patch', required=True)
    b.add_argument('--list', required=True)
    b.add_argument('--meta', required=True)
    b.add_argument('a'); b.add_argument('b'); b.add_argument('out')
    args = ap.parse_args()
    build(args)


if __name__ == '__main__':
    main()
