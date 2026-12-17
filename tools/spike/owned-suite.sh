#!/usr/bin/env bash
# tools/spike/owned-suite.sh -- run the WHOLE fixture suite with an ownership
# flag forced on, and say what broke and why.
#
# The owned-* fixtures are written to corner an ownership implementation.
# This asks the other question: what does the flag do to ordinary programs
# -- the ~4,700 fixtures that never mention it?  Each is put in one class:
#
#   REFUSED   the compiler rejected it with the flag's own error (TUR-E0724)
#   WRONG     it built and ran, and printed something else (or crashed)
#   BUILD     it failed to build for another reason
#   SNAPSHOT  only its expected.c differs (the flag changed the emitted C)
#
# Fixtures whose own `flags` file enables owned-containers are left out of
# the tally: with both flags on they measure nothing.
#
# usage:  bash tools/spike/owned-suite.sh [--enable=<flag>]      (default owned-sig)
#         bash tools/spike/owned-suite.sh --classify <suite.log> (no run)
# env:    SUITE_OUT=<dir>   where the log and lists go (default: a temp dir)
#
# The suite is not compiled with a sanitizer, so WRONG undercounts: a
# use-after-free that happens to print the right answer passes.  Run any
# fixture alone under ASan with tools/spike/owned-score.sh's flags to check.
set -u
cd "$(dirname "$0")/../.."
ROOT=$(pwd)
FLAG="--enable=owned-sig"
LOG=""
while [ $# -gt 0 ]; do
    case "$1" in
        --enable=*) FLAG="$1" ;;
        --classify) LOG="$2"; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
    shift
done
OUT="${SUITE_OUT:-$(mktemp -d "${TMPDIR:-/tmp}/owned-suite.XXXXXX")}"
mkdir -p "$OUT"

if [ -z "$LOG" ]; then
    # tests/run.sh takes its compiler from $TUR and its -L from where that
    # lives: a wrapper beside a link to the real build's src/.
    mkdir -p "$OUT/wrap"
    printf '#!/bin/bash\nexec %s/build/tur %s "$@"\n' "$ROOT" "$FLAG" > "$OUT/wrap/tur"
    chmod +x "$OUT/wrap/tur"
    ln -sfn "$ROOT/build/src" "$OUT/wrap/src"
    LOG="$OUT/suite.log"
    echo "owned-suite: running tests/run.sh with $FLAG (about ten minutes)" >&2
    TUR="$OUT/wrap/tur" bash tests/run.sh > "$LOG" 2>&1
fi

python3 - "$LOG" "$OUT" "$ROOT" "$FLAG" <<'EOF'
import collections, glob, os, re, subprocess, sys
log_path, out, root, flag = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
log = open(log_path, errors='replace').read()
both = set()
for f in glob.glob('tests/fixtures/*/flags') + glob.glob('tests/fixtures/errors/*/flags'):
    if 'owned-containers' in open(f).read():
        both.add(os.path.basename(os.path.dirname(f)))
blocks = re.split(r'\n(?=FAIL |PASS |summary:)', log)
cls, reasons, n_pass = {}, collections.defaultdict(set), 0
for b in blocks:
    m = re.match(r'(PASS|FAIL) (\S+)(?: \S+ (.*))?', b)
    if not m:
        continue
    kind, name, why = m.group(1), m.group(2), (m.group(3) or '').split('\n')[0]
    if name in both:
        continue
    if kind == 'PASS':
        n_pass += 1
        continue
    found = re.findall(r'owner not placed: ([^\n]*)', b)
    if found:
        cls[name] = 'REFUSED'
        for r in found:
            r = re.sub(r" \('.*", '', r)
            r = re.sub(r' \(the loop.*', '', r)
            reasons[r].add(name)
    elif name in cls:
        continue
    elif 'codegen mismatch' in why:
        cls[name] = 'SNAPSHOT'
    elif 'build failed' in why or 'emit-c' in why:
        cls[name] = 'BUILD'
    else:
        # A fixture that checks the compiler's own output (a hook, a --dump
        # report) fails without the refusal in the log: ask the compiler.
        found = []
        for d in ('tests/fixtures/' + name, 'tests/fixtures/errors/' + name):
            src = os.path.join(d, 'input.tur')
            if os.path.exists(src):
                try:
                    r = subprocess.run([os.path.join(root, 'build/tur'), flag, 'check', src],
                                       capture_output=True, text=True, timeout=120)
                    found = re.findall(r'owner not placed: ([^\n]*)', r.stderr)
                except Exception:
                    pass
        if found:
            cls[name] = 'REFUSED'
            for r in found:
                r = re.sub(r" \('.*", '', r)
                r = re.sub(r' \(the loop.*', '', r)
                reasons[r].add(name)
        else:
            cls[name] = 'WRONG'
tally = collections.Counter(cls.values())
total = n_pass + len(cls)
print(f"owned-suite: {total} ordinary fixtures ({len(both)} that enable owned-containers left out)")
print(f"  PASS      {n_pass}")
for k in ('REFUSED', 'WRONG', 'BUILD', 'SNAPSHOT'):
    print(f"  {k:9s} {tally.get(k, 0)}")
    with open(os.path.join(out, k.lower() + '.txt'), 'w') as fh:
        fh.write(''.join(n + '\n' for n in sorted(cls) if cls[n] == k))
if reasons:
    print("refusal reasons (fixtures; one fixture can have several):")
    for r, ns in sorted(reasons.items(), key=lambda kv: -len(kv[1])):
        print(f"  {len(ns):4d}  {r}")
print(f"lists: {out}/{{refused,wrong,build,snapshot}}.txt   log: {log_path}")
EOF
