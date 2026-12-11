#!/usr/bin/env python3
"""Generate the fips-vectors settle exporter's adaptations of pinned upstream tests.

Each output is the upstream file with only mechanical, listed adaptations:
inner docs become plain comments (include! forbids inner attributes), `alloc::`
becomes `std::`, `crate::` paths name the dependency or the vendored model,
`#[test]` attributes are dropped and an explicit registration function is
appended. Assertion bodies are never edited. --check reports drift.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'tools/fips-vectors/src/settle'
PIN = '6e44e88b7f89cceea36f8c02e9b4d1baa1882801'
BASE = 'crates/fips-core/src/proto/settle'
MODEL_TESTS = ['classify', 'close', 'crossing', 'gates', 'loops', 'redial', 'roam']
# Tests whose bodies construct the table's private `Ops` or write its private
# answer map; they cannot run from outside fips-core and are ported natively
# in libfips-core/tests/test_settle_table.c instead.
TABLE_NATIVE = {
    'held_beside_an_answer',
    'holding_a_peer_on_its_link_with_an_answers_session_installs_the_answers_lease_there_and_retires_the_answers_link',
    'holding_a_peer_on_a_link_known_capable_leaves_its_record_not_capable_as_the_renewed_bundle_is',
    'holding_a_peer_on_its_link_with_an_answers_session_rebuilds_from_the_carry_as_responder',
    'holding_a_peer_not_held_frees_the_answers_lease_and_retires_its_link',
    'moving_a_peer_onto_an_answers_link_installs_the_answers_lease_there_and_retires_the_link_it_held',
    'moving_a_peer_onto_an_answers_link_keeps_whether_it_was_heard_its_install_instant_and_its_last_frame',
    'moving_a_peer_not_held_frees_the_answers_lease_and_retires_its_link',
}


def show(upstream, rev, path):
    return subprocess.run(['git', '-C', upstream, 'show', f'{rev}:{path}'], check=True,
                          capture_output=True, text=True).stdout


def rustfmt(text):
    return subprocess.run(['rustfmt', '--edition', '2024', '--emit', 'stdout', '--quiet'],
                          input=text, check=True, capture_output=True, text=True).stdout


def inner_docs(text):
    return re.sub(r'(?m)^//!( ?)', r'//\1', text)


def tests_of(text):
    return re.findall(r'(?m)^#\[test\]\n(?:#\[[^\n]*\]\n)*fn ([a-z0-9_]+)\(', text)


def strip_fns(text, names):
    """Remove whole top-level items named in `names`, with their doc comments."""
    out, lines, i = [], text.split('\n'), 0
    while i < len(lines):
        j = i
        while j < len(lines) and (lines[j].startswith('///') or lines[j].startswith('#[')):
            j += 1
        m = re.match(r'fn ([a-z0-9_]+)\b', lines[j]) if j < len(lines) else None
        if m and m.group(1) in names:
            depth, k, seen = 0, j, False
            while True:
                depth += lines[k].count('{') - lines[k].count('}')
                seen = seen or '{' in lines[k]
                k += 1
                if seen and depth == 0:
                    break
            while out and out[-1] == '':
                out.pop()
            out.append('')
            i = k
            while i < len(lines) and lines[i] == '':
                i += 1
            continue
        out.append(lines[i])
        i += 1
    return '\n'.join(out)


def header(rel, extra):
    return f'// Adapted from fips {PIN[:12]} {BASE}/{rel}.\n' + extra


def model_test(src, name):
    rel = f'model/tests/{name}.rs'
    tests = tests_of(src)
    body = inner_docs(src).replace('alloc::', 'std::')
    body = body.replace('use crate::proto::settle::model::', 'use crate::settle::upstream_model::')
    body = re.sub(r'(?m)^#\[test\]\n', '', body)
    reg = ['', 'pub(super) fn run_cases() -> Vec<serde_json::Value> {', '    let mut traces = Vec::new();']
    for t in tests:
        reg += [f'    super::super::begin_case("{rel}::{t}");', f'    {t}();',
                '    traces.push(super::super::finish_case());']
    reg += ['    traces', '}', '']
    text = header(rel, '// Only imports and test registration are adapted; assertion bodies are preserved.\n')
    return rustfmt(text + body.rstrip('\n') + '\n' + '\n'.join(reg)), len(tests)


def model_mod(src):
    rel = 'model/tests/mod.rs'
    body = inner_docs(src).replace('alloc::', 'std::')
    body = re.sub(r'(?m)^mod [a-z]+;\n', '', body)
    body = re.sub(r'(?m)^\n(?=\n)', '', body, count=1)
    body = body.replace('use super::judge::{', 'use super::{')
    body = re.sub(r'(?m)^#\[cfg\(test\)\]\n', '', body)
    text = header(rel, '// Only imports and test registration are adapted; assertion bodies are preserved.\n')
    return rustfmt(text + body), 0


def table_tests(src):
    rel = 'tests/table.rs'
    tests = [t for t in tests_of(src) if t not in TABLE_NATIVE]
    body = strip_fns(src, TABLE_NATIVE)
    body = inner_docs(body).replace('alloc::', 'std::')
    body = body.replace('use crate::testutil::TestInstant;\n', '')
    body = body.replace('use super::*;\n', 'use super::super::At as TestInstant;\nuse super::*;\n', 1)
    body = body.replace('crate::', 'fips_core::')
    body = re.sub(r'(?m)^#\[test\]\n', '', body)
    body = body.replace(
        '    let mut key = [0u8; 33];\n    key[..4].copy_from_slice(&n.to_be_bytes());\n'
        '    EphemeralDigest::of_noise_msg1(&key).expect("33 bytes carry an ephemeral")\n',
        '    super::note_ephemeral(n)\n')
    body = re.sub(r'table\s*\.gates\s*\.ended\(', 'table.record_ended(', body)
    body = re.sub(r'(\b[a-z_.]+)\s*\.gates_mut\(\)\s*\.0\s*\.(bar|chained|flipped)\(', r'\1.record_\2(', body)
    body = re.sub(r'\n\s*\| Output::Hold \{ \.\. \}\n\s*\| Output::Settle \{ \.\. \}\)', ')', body)
    body = re.sub(r'\n\s*Output::Hold \{ \.\. \} => "Hold",\n\s*Output::Settle \{ \.\. \} => "Settle",', '', body)
    reg = ['', 'pub(super) fn run() -> Vec<serde_json::Value> {', '    let mut traces = Vec::new();']
    for t in tests:
        reg += [f'    super::begin_case("{t}");', f'    {t}();', '    traces.push(super::finish_case());']
    reg += ['    traces', '}', '']
    text = header(rel, '// Only imports, test registration, digest observation and the private gate\n'
                       '// writers are adapted; candidate-only output arms are absent from test-hooks.\n'
                       '// Tests that construct the private Ops are ported natively in C.\n')
    return rustfmt(text + body.rstrip('\n') + '\n' + '\n'.join(reg)), len(tests)


def vendored(src, name):
    rel = f'model/{name}.rs'
    note = (f'// Vendored from fips {PIN} {BASE}/{rel}: the model is cfg(test)-only\n'
            '// upstream. Identical except every `alloc::` path reads `std::`.\n')
    return note + src.replace('alloc::', 'std::'), 0


def jobs(upstream, rev, base):
    yield 'upstream_model/history.rs', vendored(show(upstream, rev, f'{base}/model/history.rs'), 'history')
    yield 'upstream_model/judge.rs', vendored(show(upstream, rev, f'{base}/model/judge.rs'), 'judge')
    yield 'model_tests/mod.rs', model_mod(show(upstream, rev, f'{base}/model/tests/mod.rs'))
    for n in MODEL_TESTS:
        yield f'model_tests/{n}.rs', model_test(show(upstream, rev, f'{base}/model/tests/{n}.rs'), n)
    yield 'table_tests.rs', table_tests(show(upstream, rev, f'{base}/tests/table.rs'))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--upstream', required=True, help='a fips clone holding the pin')
    p.add_argument('--check', action='store_true')
    a = p.parse_args()
    stale = []
    for rel, (text, n) in jobs(a.upstream, PIN, BASE):
        path = OUT / rel
        if a.check:
            if not path.exists() or path.read_text() != text:
                stale.append(rel)
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        print(f'{rel}: {n} registered tests' if n else rel)
    if stale:
        sys.exit('stale adaptations: ' + ', '.join(stale))


if __name__ == '__main__':
    main()
