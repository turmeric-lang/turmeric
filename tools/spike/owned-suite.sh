#!/usr/bin/env bash
# tools/spike/owned-suite.sh -- run the WHOLE fixture suite with an ownership
# flag forced on, and say what broke and why.
#
# The owned-* fixtures are written to corner an ownership implementation.
# This asks the other question: what does the flag do to ordinary programs
# -- the ~4,700 fixtures that never mention it?  Each is put in one class:
#
#   REFUSED   the compiler rejected it with the flag's own error: TUR-E0724
#             under owned-sig; TUR-E0719, TUR-E0720 or TUR-E0005 (a move the
#             flag adds) under owned-containers
#   WRONG     it built and ran, and printed something else (or crashed)
#   BUILD     it failed to build for another reason
#   SNAPSHOT  only its expected.c differs (the flag changed the emitted C)
#
# Fixtures whose own `flags` file enables owned-containers are left out of
# the tally: with both flags on they measure nothing.
#
# usage:  bash tools/spike/owned-suite.sh [--enable=<flag>] [--asan]  (default owned-sig)
#         bash tools/spike/owned-suite.sh --classify <suite.log>      (no run)
# env:    SUITE_OUT=<dir>   where the log and lists go (default: a temp dir)
#
# Without --asan the fixture programs carry no sanitizer, so WRONG
# undercounts: a use-after-free that happens to print the right answer
# passes.  --asan builds every fixture program with AddressSanitizer (the
# Debug build's runtime archive carries it), so a double free or a use after free aborts the
# program and the fixture lands in WRONG; asan.txt then lists the fixtures
# whose stderr holds an AddressSanitizer report.  Leak detection is off in
# that mode -- leaks are tools/spike/owned-score.sh's question -- and a
# program that is merely slower under ASan shows up as "timed out", which
# the WRONG list keeps apart from a memory error.
set -u
cd "$(dirname "$0")/../.."
ROOT=$(pwd)
FLAG="--enable=owned-sig"
LOG=""
ASAN=0
while [ $# -gt 0 ]; do
    case "$1" in
        --enable=*) FLAG="$1" ;;
        --asan) ASAN=1 ;;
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
    if [ "$ASAN" = 1 ]; then
        # run.sh's own warning set (its ratchet self-test needs
        # -Wfloat-conversion), at -O1 -g with ASan.
        echo "owned-suite: running tests/run.sh with $FLAG under ASan (about forty minutes)" >&2
        ASAN_OPTIONS=detect_leaks=0 \
        TUR_CC_FLAGS="-O1 -g -std=c99 -Wall -Wfloat-conversion -Werror=implicit-function-declaration -fno-strict-aliasing -fsanitize=address -L$ROOT/build/src" \
        TUR="$OUT/wrap/tur" bash tests/run.sh > "$LOG" 2>&1
    else
        echo "owned-suite: running tests/run.sh with $FLAG (about ten minutes)" >&2
        TUR="$OUT/wrap/tur" bash tests/run.sh > "$LOG" 2>&1
    fi
fi

python3 - "$LOG" "$OUT" "$ROOT" "$FLAG" <<'EOF'
import collections, glob, os, re, subprocess, sys
log_path, out, root, flag = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
log = open(log_path, errors='replace').read()
both = set()
for f in glob.glob('tests/fixtures/*/flags') + glob.glob('tests/fixtures/errors/*/flags'):
    if 'owned-containers' in open(f).read():
        both.add(os.path.basename(os.path.dirname(f)))
# A `--dump-*` fixture's stderr can run into another fixture's result line
# (`cps-coloring: PASS name`), which would then be counted nowhere: break the
# line before a result for a fixture that has none of its own.
at_start = set(re.findall(r'^(?:PASS|FAIL) (\S+)', log, re.M))
def unglue(m):
    n = m.group(2)
    known = n not in at_start and os.path.isdir(os.path.join('tests/fixtures', n))
    return ('\n' if known else '') + m.group(0)
log = re.sub(r'(?<=[^\n])(PASS|FAIL) (\S+)', unglue, log)
blocks = re.split(r'\n(?=FAIL |PASS |summary:)', log)
cls, reasons, n_pass = {}, collections.defaultdict(set), 0
# What counts as the flag's own refusal: owned-sig's TUR-E0724, or
# owned-containers' two (TUR-E0719 an `^own` argument that is no owner,
# TUR-E0720 an element borrow kept across a drop), by their codes.
REFUSAL = (r'owner not placed: ([^\n]*)' if 'owned-sig' in flag
           else r'error \[(TUR-E07(?:19|20)|TUR-E0005)\]')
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
    found = re.findall(REFUSAL, b)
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
                    found = re.findall(REFUSAL, r.stderr)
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
# A WRONG fixture whose program died on a sanitizer report (only an --asan
# run produces these): the block in the log, or the stderr the run left.
asan, timed = [], []
for n in sorted(cls):
    if cls[n] != 'WRONG':
        continue
    text = ''.join(b for b in blocks if re.match(r'FAIL ' + re.escape(n) + r'\b', b))
    for d in ('tests/fixtures/' + n, 'tests/fixtures/errors/' + n):
        try:
            text += open(os.path.join(d, 'actual.stderr'), errors='replace').read()
        except OSError:
            pass
    if 'ERROR: AddressSanitizer' in text:
        asan.append(n)
    elif 'timed out' in text:
        timed.append(n)
with open(os.path.join(out, 'asan.txt'), 'w') as fh:
    fh.write(''.join(n + '\n' for n in asan))
with open(os.path.join(out, 'timedout.txt'), 'w') as fh:
    fh.write(''.join(n + '\n' for n in timed))
print(f"  of WRONG: {len(asan)} with an AddressSanitizer report, {len(timed)} timed out")
if reasons:
    print("refusal reasons (fixtures; one fixture can have several):")
    for r, ns in sorted(reasons.items(), key=lambda kv: -len(kv[1])):
        print(f"  {len(ns):4d}  {r}")
print(f"lists: {out}/{{refused,wrong,build,snapshot,asan,timedout}}.txt   log: {log_path}")
EOF
