#!/usr/bin/env python3
"""Source fences for the settlement port: the C equivalents of upstream's
structural checks (nostrc-f12v2.8). Usage: check_settle_structure.py LIBFIPS_CORE
[--self-test]. Rules:
  classes   every file under src/proto/settle and include/fips/proto/settle
            is core, test-only or data; an unclassified file fails
  archive   CMake's FIPS_SETTLE_SOURCES is exactly the core sources
  hooks     test-only sources #error without FIPS_TEST_HOOKS; test-only
            headers declare nothing outside #ifdef FIPS_TEST_HOOKS
  fences    core never includes the model or parity; the model (the
            independent judge, upstream's Beside rule) includes no core
            settle header
  switches  no `default:` in core sources (-Wswitch must see every kind);
            parity.c, the test-only trace parser, is allowed
  setters   no public fips_settle_*_set* function pokes core state
  retired   RekeySide, retired upstream, is named nowhere
  extensions every C-local executor extension (an input or refusal no
            upstream vector may exercise) is declared under a C-local comment
            in the public headers and explicitly refused by the diff runner
"""
import os, re, shutil, sys, tempfile

CORE_C = {"params.c", "links.c", "legs.c", "gates.c", "table.c", "join.c"}
CORE_H = {"settle.h", "gates.h", "input.h", "output.h", "table.h", "join.h", "faults.h"}
TEST_C = {"faults.c", "parity.c", "model/history.c", "model/judge.c"}
TEST_H = {"parity.h", "model/history.h", "model/judge.h"}
DATA = {"faults_data.inc", "parity_data.inc", "README.md", "model/README.md",
        "upstream/README.md", "upstream/current.txt", "upstream/parity.txt", "upstream/rules.txt"}
CORE_INCLUDES = re.compile(r'#include\s*[<"]fips/proto/settle/(model/|parity\.h)')
MODEL_INCLUDES = re.compile(r'#include\s*[<"]fips/proto/settle/(?!model/)')
SETTER = re.compile(r"\bfips_settle_\w*_set(_\w+)?\s*\(")
RETIRED = re.compile(r"RekeySide|rekey_side|REKEY_SIDE")
EXTENSIONS = ("FIPS_SETTLE_IN_STAGE_REPLACE", "FIPS_SETTLE_GATE_RETIRED", "FIPS_SETTLE_GATE_COOLING")
DIFF_RUNNER = "tests/diff/settle.c"


def walk(base):
    out = []
    for root, _, files in os.walk(base):
        for f in files:
            out.append(os.path.relpath(os.path.join(root, f), base).replace(os.sep, "/"))
    return sorted(out)


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def strip_comments(text):
    return re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)


def outside_hooks(text):
    """Lines of `text` declaring FIPS_CORE_API outside #ifdef FIPS_TEST_HOOKS."""
    bad, stack = [], []
    for n, line in enumerate(text.splitlines(), 1):
        s = line.strip()
        if re.match(r"#\s*if", s):
            stack.append(bool(re.match(r"#\s*ifdef\s+FIPS_TEST_HOOKS\b", s)))
        elif re.match(r"#\s*endif", s) and stack:
            stack.pop()
        elif "FIPS_CORE_API" in s and not any(stack):
            bad.append(n)
    return bad


def check(lib):
    errors = []
    src, inc = os.path.join(lib, "src/proto/settle"), os.path.join(lib, "include/fips/proto/settle")
    for rel in walk(src):
        if rel not in CORE_C | TEST_C | DATA:
            errors.append(f"classes: src/proto/settle/{rel} is not classified")
    for rel in walk(inc):
        if rel not in CORE_H | TEST_H:
            errors.append(f"classes: include/fips/proto/settle/{rel} is not classified")
    for rel in CORE_C | TEST_C:
        if not os.path.exists(os.path.join(src, rel)):
            errors.append(f"classes: src/proto/settle/{rel} is missing")
    m = re.search(r"set\(FIPS_SETTLE_SOURCES([^)]*)\)", read(os.path.join(lib, "CMakeLists.txt")))
    listed = set(re.findall(r"src/proto/settle/([\w/]+\.c)", m.group(1))) if m else set()
    if listed != CORE_C:
        errors.append(f"archive: FIPS_SETTLE_SOURCES is {sorted(listed)}, want {sorted(CORE_C)}")
    for rel in sorted(TEST_C):
        path = os.path.join(src, rel)
        if os.path.exists(path) and not re.match(r"#ifndef FIPS_TEST_HOOKS\s*\n#error ", read(path)):
            errors.append(f"hooks: src/proto/settle/{rel} does not #error without FIPS_TEST_HOOKS")
    for rel in sorted(TEST_H):
        path = os.path.join(inc, rel)
        if os.path.exists(path):
            for n in outside_hooks(strip_comments(read(path))):
                errors.append(f"hooks: include/fips/proto/settle/{rel}:{n} declares outside FIPS_TEST_HOOKS")
    core = [(f"src/proto/settle/{r}", os.path.join(src, r)) for r in sorted(CORE_C)] + \
           [(f"include/fips/proto/settle/{r}", os.path.join(inc, r)) for r in sorted(CORE_H)]
    model = [(f"src/proto/settle/{r}", os.path.join(src, r)) for r in sorted(TEST_C) if r.startswith("model/")] + \
            [(f"include/fips/proto/settle/{r}", os.path.join(inc, r)) for r in sorted(TEST_H) if r.startswith("model/")]
    for name, path in core:
        if not os.path.exists(path):
            continue
        text = strip_comments(read(path))
        for n, line in enumerate(text.splitlines(), 1):
            if CORE_INCLUDES.search(line):
                errors.append(f"fences: {name}:{n} includes the model or parity")
            if name.endswith(".c") and re.search(r"\bdefault\s*:", line):
                errors.append(f"switches: {name}:{n} has a default: label")
            if name.endswith(".h") and SETTER.search(line):
                errors.append(f"setters: {name}:{n} exposes a setter")
    for name, path in model:
        if not os.path.exists(path):
            continue
        for n, line in enumerate(strip_comments(read(path)).splitlines(), 1):
            if MODEL_INCLUDES.search(line):
                errors.append(f"fences: {name}:{n} (the independent model) includes a core settle header")
    scan = [os.path.join(src, r) for r in walk(src)] + [os.path.join(inc, r) for r in walk(inc)]
    tests = os.path.join(lib, "tests")
    for root, _, files in os.walk(tests):
        scan += [os.path.join(root, f) for f in files if "settle" in f and f.endswith((".c", ".h", ".py", ".md"))]
    me = os.path.abspath(__file__)
    for path in scan:
        if os.path.abspath(path) == me:
            continue
        try:
            text = read(path)
        except UnicodeDecodeError:
            continue
        for n, line in enumerate(text.splitlines(), 1):
            if RETIRED.search(line):
                errors.append(f"retired: {os.path.relpath(path, lib)}:{n} names RekeySide")
    errors += extensions(lib, inc)
    return errors, len(scan)


def comment_above(lines, n):
    """The declaration line and the comment block directly above it."""
    block, i = [lines[n]], n - 1
    while i >= 0 and re.match(r"\s*(/\*|\*)|.*\*/\s*$", lines[i]):
        block.append(lines[i])
        if lines[i].lstrip().startswith("/*"):
            break
        i -= 1
    return block


def extensions(lib, inc):
    errors = []
    headers = {r: read(os.path.join(inc, r)).splitlines() for r in sorted(CORE_H) if os.path.exists(os.path.join(inc, r))}
    runner = os.path.join(lib, DIFF_RUNNER)
    statements = strip_comments(read(runner)).split(";") if os.path.exists(runner) else []
    for token in EXTENSIONS:
        declared = [(r, n) for r, lines in headers.items() for n, line in enumerate(lines)
                    if re.search(r"^\s*(\w+\s*,\s*)*" + token + r"\b\s*(,|$|/\*)", line)]
        if not declared:
            errors.append(f"extensions: {token} is declared in no core header")
        for r, n in declared:
            if not any("C-local" in line for line in comment_above(headers[r], n)):
                errors.append(f"extensions: include/fips/proto/settle/{r}:{n + 1} declares {token} without a C-local comment")
        if not any(token in st and 'REQUIRE(!"' in st for st in statements):
            errors.append(f"extensions: {DIFF_RUNNER} does not refuse {token}")
    return errors


PLANTS = [
    ("classes", "src/proto/settle/stray.c", None, "int stray;\n"),
    ("archive", "CMakeLists.txt", "src/proto/settle/join.c)", "src/proto/settle/join.c src/proto/settle/parity.c)"),
    ("hooks", "src/proto/settle/model/judge.c", "#ifndef FIPS_TEST_HOOKS", "#ifndef FIPS_TEST_HOOKS_X"),
    ("hooks", "include/fips/proto/settle/parity.h", "#ifdef FIPS_TEST_HOOKS", "#ifdef FIPS_TEST_HOOKS\n#endif\nFIPS_CORE_API int planted(void);\n#ifdef FIPS_TEST_HOOKS"),
    ("fences", "src/proto/settle/gates.c", "#include <string.h>", "#include <string.h>\n#include <fips/proto/settle/model/judge.h>"),
    ("fences", "src/proto/settle/model/history.c", "#include <fips/proto/settle/model/history.h>", "#include <fips/proto/settle/model/history.h>\n#include <fips/proto/settle/table.h>"),
    ("switches", "src/proto/settle/table.c", "#include <string.h>", "#include <string.h>\nstatic int planted(int k) { switch (k) { default: return 0; } }"),
    ("setters", "include/fips/proto/settle/table.h", "#ifdef FIPS_TEST_HOOKS", "FIPS_CORE_API void fips_settle_table_set_held(void);\n#ifdef FIPS_TEST_HOOKS"),
    ("retired", "src/proto/settle/legs.c", "#include <string.h>", "#include <string.h>\n/* RekeySide */"),
    ("extensions", DIFF_RUNNER, 'REQUIRE(!"the C-local H1 memory', 'REQUIRE(1 || !"the C-local H1 memory'),
    ("extensions", DIFF_RUNNER, 'case FIPS_SETTLE_IN_STAGE_REPLACE: REQUIRE(!"', 'case FIPS_SETTLE_IN_STAGE_REPLACE: REQUIRE(1 || !"'),
    ("extensions", "include/fips/proto/settle/gates.h", "C-local H1 memory (table.h)", "H1 memory (table.h)"),
]


def self_test(lib):
    scratch = tempfile.mkdtemp(prefix="settle-structure-")
    try:
        for rule, rel, old, new in PLANTS:
            root = os.path.join(scratch, "lib")
            shutil.rmtree(root, ignore_errors=True)
            for part in ("src/proto/settle", "include/fips/proto/settle"):
                shutil.copytree(os.path.join(lib, part), os.path.join(root, part))
            shutil.copy(os.path.join(lib, "CMakeLists.txt"), os.path.join(root, "CMakeLists.txt"))
            os.makedirs(os.path.join(root, os.path.dirname(DIFF_RUNNER)))
            shutil.copy(os.path.join(lib, DIFF_RUNNER), os.path.join(root, DIFF_RUNNER))
            path = os.path.join(root, rel)
            if old is None:
                text = new
            else:
                text = read(path)
                assert old in text, f"plant anchor {old!r} missing from {rel}"
                text = text.replace(old, new, 1)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            errors, _ = check(root)
            if not any(e.startswith(rule + ":") for e in errors):
                print(f"self-test: planted {rule} violation in {rel} was not caught", file=sys.stderr)
                return 1
        print(f"settle structure self-test: {len(PLANTS)} planted violations caught")
        return 0
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def main(argv):
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    lib = os.path.abspath(argv[1])
    errors, scanned = check(lib)
    for e in errors:
        print(e, file=sys.stderr)
    if errors:
        return 1
    print(f"settle structure: {len(CORE_C)+len(CORE_H)} core, {len(TEST_C)+len(TEST_H)} test-only, {len(DATA)} data files; {scanned} files scanned clean")
    return self_test(lib) if "--self-test" in argv[2:] else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
