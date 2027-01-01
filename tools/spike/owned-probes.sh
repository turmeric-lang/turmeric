#!/usr/bin/env bash
# owned-probes.sh -- small programs written to attack the owned-sig rules.
#
# Each tools/spike/probes/*.tur starts with `;; expect: clean` (it must build,
# run with no sanitizer error and free everything) or `;; expect: refused`
# (the compiler must reject it with TUR-E0724).  A probe that does anything
# else is a hole in the rules, or a rule that got coarser.
#
# A probe may say what it must print, on a line `;; prints: 1 2 3`: its
# standard output, lines joined by one space (checked when it runs, clean or
# leaking).  tools/spike/owned-probe-prints.py writes the line from what the
# probe prints with the flag off.
# A probe may also say which warning its build must give, on a line of its
# own: `;; warns: TUR-W0725` (or `TUR-W0721`, `TUR-W0726`, `TUR-W0727`, `TUR-W0728`, `TUR-W0729`, `TUR-W0730`, `TUR-W0731`, `TUR-W0732`, `TUR-W0733`), or `;; warns:
# none` for none of the "this is kept, not freed" warnings.
#
#   bash tools/spike/owned-probes.sh [--enable=owned-sig]
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
TUR=${TUR:-$root/build/tur}
flags=("${@:---enable=owned-sig}")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ok=0; bad=0
# PROBES=<glob> checks only the matching probes (e.g. PROBES='n3[45]?')
# PROBE_DIR=<dir under tools/spike> reads another set (e.g. PROBE_DIR=reports)
for f in "$here"/${PROBE_DIR:-probes}/${PROBES:-*}.tur; do
    name=$(basename "$f" .tur)
    want=$(sed -n '1s/^;; expect: //p' "$f")
    got=clean
    if ! TUR_NO_GLOBAL_SPICES=1 TUR_RUNTIME=source \
         TUR_CC_FLAGS="-O1 -g -std=c99 -Wall -Wfloat-conversion -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src" \
         "$TUR" "${flags[@]}" build "$f" -o "$tmp/$name.bin" >"$tmp/$name.build" 2>&1; then
        if grep -q 'TUR-E0724' "$tmp/$name.build"; then got=refused; else got=build-error; fi
    elif ! ASAN_OPTIONS=detect_leaks=1:exitcode=23 LSAN_OPTIONS=use_stacks=0:use_registers=0 \
           "$tmp/$name.bin" >"$tmp/$name.out" 2>"$tmp/$name.err"; then
        if grep -q 'LeakSanitizer' "$tmp/$name.err"; then got=leak; else got=UNSOUND; fi
    fi
    # (tests/run.sh fails a fixture on these, its ccwarn_pat: the emitted C
    # confuses a pointer with an integer or a float, or frees a word that is
    # not heap)
    if grep -qE '\[-W(int-conversion|incompatible-pointer-types|free-nonheap-object|float-conversion)\]' "$tmp/$name.build"; then
        got="$got+cc-warning"
    fi
    # `;; prints: 1 2 3`: what a program that built and ran must print, its
    # lines joined by one space.  (Without it only the sanitizers judge a
    # probe: hole 30, a wrong answer with no sanitizer error, needs this.)
    prints=$(sed -n 's/^;; prints: //p' "$f" | head -1)
    # (LeakSanitizer ends a leaking run before its standard output is
    # flushed to a file: run it once more without the leak check)
    if [ -n "$prints" ] && [ "$got" = leak ]; then
        ASAN_OPTIONS=detect_leaks=0 "$tmp/$name.bin" >"$tmp/$name.out" 2>/dev/null
    fi
    if [ -n "$prints" ] && { [ "$got" = clean ] || [ "$got" = leak ]; } && \
       [ "$(tr '\n' ' ' < "$tmp/$name.out" | sed 's/  */ /g; s/^ //; s/ $//')" != "$prints" ]; then
        got="$got+wrong-output"
    fi
    warns=$(sed -n 's/^;; warns: //p' "$f" | head -1)
    if [ "$warns" = none ]; then
        if grep -qE 'TUR-W07(2[156789]|3[0123])' "$tmp/$name.build"; then got="$got+unexpected-warning"; fi
    elif [ -n "$warns" ]; then
        if ! grep -q "warning \[$warns\]" "$tmp/$name.build"; then got="$got+no-$warns"; fi
    fi
    if [ "$got" = "$want" ]; then ok=$((ok + 1)); else bad=$((bad + 1)); echo "PROBE FAIL $name: expected $want, got $got"; fi
done
echo "owned-probes: $ok as expected, $bad not"
[ "$bad" -eq 0 ]
