#!/usr/bin/env bash
# tools/spike/owned-score.sh -- score an ownership implementation against the
# owned-* fixtures.
#
# Every fixture under tests/fixtures/ whose `flags` file names
# --enable=owned-sig is built with that flag REPLACED by the flags given
# here (until 2027-01-01 the set was the fixtures of --enable=owned-containers,
# a flag since removed: 229 of its 333 programs are in this set now, and the
# 104 owned-sig refuses are error fixtures that tests/run.sh runs), compiled under AddressSanitizer exactly as tests/run-leak-check.sh
# compiles it, run, and put in one of five classes:
#
#   CLEAN     built, printed its expected.stdout, and LeakSanitizer is silent
#   LEAK      built, printed its expected.stdout, LeakSanitizer reports leaked memory
#   REFUSED   `tur` rejected the program with a diagnostic (a compile error)
#   UNSOUND   a use-after-free / double free / crash / wrong stdout
#   CCFAIL    `tur` accepted it and the C compiler rejected the emitted C
#
# A program that built may also get a CCWARN line: its emitted C draws a
# warning tests/run.sh fails a fixture on.  That count should be 0.
#
# Two more extra lines, neither a verdict.  SILENT: a LEAK whose build gave no
# TUR-W07xx warning -- the bar "every leak warns" is this count at 0.
# WARNCLEAN: a CLEAN program whose build said a local is never freed
# (TUR-W0726, TUR-W0727, TUR-W0731) -- a
# wrong warning, or a leak LeakSanitizer does not see.  Should be 0 too.
#
# Usage:
#   bash tools/spike/owned-score.sh                              # no flag: today's behaviour
#   bash tools/spike/owned-score.sh --enable=owned-sig           # the fixtures as they are run
#   bash tools/spike/owned-score.sh --enable=<other>             # anything else
#
# Environment: TUR (default ./build/tur), SCORE_JOBS (default nproc),
# SCORE_FILTER (a grep -E pattern on the fixture name), SCORE_OUT (a directory
# that keeps each fixture's class and logs; default a temp dir, removed).
#
# SCORE_SET=leak-check scores another set: every top-level fixture that
# carries `requires.leak-check` and whose own flags name neither ownership
# experiment -- the ordinary programs tests/run-leak-check.sh holds
# leak-free.  With no flag they are CLEAN (that is the gate); a LEAK there
# under a flag is a leak the flag adds, and SILENT one it adds with nothing
# said.  Each is built with its own flags and the flags given here.
#
# SCORE_STACKS=1 builds for whole allocation stacks; see
# tools/spike/owned-leak-sites.py, which checks that a leak's warning is
# for a function the leaked allocation came through.
#
# Prints one line per fixture and a summary.  Exit status is always 0: this is
# a measurement, not a gate.
set -uo pipefail
cd "$(dirname "$0")/../.."

TUR="${TUR:-./build/tur}"
[ -x "$TUR" ] || { echo "owned-score: $TUR not built" >&2; exit 2; }
export TUR
export SCORE_FLAGS="$*"
JOBS="${SCORE_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
if [ -n "${SCORE_OUT:-}" ]; then
    WORK="$SCORE_OUT"; mkdir -p "$WORK"
else
    WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fi
export WORK
export TUR_NO_GLOBAL_SPICES=1
export TUR_RUNTIME="${TUR_RUNTIME:-source}"
_build_dir="$(dirname "$TUR")"
export SCORE_CC_FLAGS="-O1 -g -std=c99 -Wall -Wfloat-conversion -fno-strict-aliasing -fsanitize=address -L${_build_dir}/src"
# SCORE_STACKS=1: whole allocation stacks in the leak reports, for
# owned-leak-sites.py -- no inlining, no sibling calls, frame pointers, and
# the slow unwinder.  Not the gate's build any more, so use it on the
# programs a plain run scored LEAK (SCORE_FILTER), not for the score itself.
export SCORE_ASAN_EXTRA=""
# Seconds one program may run.  It was 60: two deep-recursion fixtures of
# the leak-check set run 37 s and 45 s alone under ASan, and with four
# programs at a time got TIMEOUT, no verdict, from binaries byte-identical
# to ones scored CLEAN an hour before (2026-12-30).
export SCORE_RUN_LIMIT="${SCORE_RUN_LIMIT:-180}"
if [ -n "${SCORE_STACKS:-}" ]; then
    SCORE_CC_FLAGS="$SCORE_CC_FLAGS -fno-inline -fno-optimize-sibling-calls -fno-omit-frame-pointer"
    SCORE_ASAN_EXTRA=":fast_unwind_on_malloc=0:malloc_context_size=60"
fi

score_one() {
    local dir="$1" name input exe flags rc summary
    name="$(basename "$dir")"
    input="$dir/input.tur"; [ -f "$input" ] || input="$dir/$name.tur"
    exe="$WORK/$name.bin"
    # The fixture's own flags, with the owned-sig enable swapped out.
    flags=""
    [ -f "$dir/flags" ] && flags="$(tr '\n' ' ' < "$dir/flags" | sed 's/--enable=owned-sig//g')"
    # (as tests/run-leak-check.sh: a `#lang saffron` program is built on plain
    # malloc/free, or the collector hides what the compiler's frees leave)
    local saffron_gc=1 first=""
    IFS= read -r first < "$input" || true
    [[ "$first" == "#lang saffron"* ]] && saffron_gc=0
    # shellcheck disable=SC2086
    if ! TUR_SAFFRON_GC="$saffron_gc" TUR_CC_FLAGS="$SCORE_CC_FLAGS" "$TUR" $flags $SCORE_FLAGS build "$input" -o "$exe" \
            > "$WORK/$name.build" 2>&1; then
        if grep -qE '^(error|.*: error) *\[?TUR-E[0-9]+' "$WORK/$name.build" \
           || grep -qE 'error \[TUR-E[0-9]+\]|error\[TUR-E[0-9]+\]|TUR-E[0-9]{4}' "$WORK/$name.build"; then
            echo "REFUSED $name $(grep -oE 'TUR-E[0-9]{4}' "$WORK/$name.build" | head -1)"
        else
            echo "CCFAIL $name"
        fi
        return
    fi
    # tests/run.sh fails a fixture whose emitted C draws one of these (its
    # ccwarn_pat).  An extra line, not a verdict: run 57 scored 207 CLEAN with
    # three such programs, and only the whole suite showed it.
    if grep -qE '\[-W(int-conversion|incompatible-pointer-types|free-nonheap-object|float-conversion)\]' \
            "$WORK/$name.build"; then
        echo "CCWARN $name"
    fi
    ASAN_OPTIONS="detect_leaks=1:exitcode=23$SCORE_ASAN_EXTRA" LSAN_OPTIONS="use_stacks=0:use_registers=0" \
        timeout "$SCORE_RUN_LIMIT" "$exe" > "$WORK/$name.out" 2> "$WORK/$name.err"
    rc=$?
    if [ "$rc" -eq 23 ]; then
        summary="$(grep -m1 'SUMMARY: AddressSanitizer' "$WORK/$name.err" || echo unknown)"
        case "$summary" in
            *"leaked in"*)
                # A leak report ends the process before its buffered stdout is
                # written, so the answer is checked on a second run without it.
                if [ -f "$dir/expected.stdout" ] && \
                   ! ASAN_OPTIONS="detect_leaks=0:exitcode=23" timeout "$SCORE_RUN_LIMIT" "$exe" 2>/dev/null \
                        | cmp -s - "$dir/expected.stdout"; then
                    echo "UNSOUND $name stdout mismatch (and it leaks)"
                # (not TUR-W0733, "a function is not checked": it names a
                # function, not what leaks, so it does not make a leak a
                # warned one here)
                elif grep -qE 'warning \[TUR-W07(2[0-9]|3[0-2])\]' "$WORK/$name.build"; then
                    echo "LEAK $name ${summary#SUMMARY: AddressSanitizer: }"
                else
                    echo "LEAK $name ${summary#SUMMARY: AddressSanitizer: } (no warning)"
                    echo "SILENT $name"
                fi ;;
            *)             echo "UNSOUND $name ${summary#SUMMARY: AddressSanitizer: }" ;;
        esac
        return
    fi
    # The run limit ran out: no verdict.  (It was scored UNSOUND, "stdout
    # mismatch (rc=124)", which two slow deep-recursion fixtures got on a
    # loaded machine from binaries identical to ones scored CLEAN.)
    if [ "$rc" -eq 124 ]; then
        echo "TIMEOUT $name ($SCORE_RUN_LIMIT s)"
        return
    fi
    if [ -f "$dir/expected.stdout" ] && ! cmp -s "$WORK/$name.out" "$dir/expected.stdout"; then
        echo "UNSOUND $name stdout mismatch (rc=$rc)"
        return
    fi
    # A clean program the build said leaks a local (TUR-W0731): the warning
    # is wrong, or the leak is one LeakSanitizer does not see.  An extra
    # line, not a verdict.
    # (not the two messages one run cannot check: a local a global's lambda
    # holds leaks when the global is assigned again, and a fresh argument of
    # a call that hands back either leaks unless it is the one handed back
    # and kept)
    # (TUR-W0726 and TUR-W0727 say "is never freed" too.  Until 2026-12-24
    # only TUR-W0731 was counted, which left about half of these out.)
    if grep -E 'warning \[TUR-W07(26|27|31)\]' "$WORK/$name.build" | grep -qvE "assigned again|kept by something that frees it"; then
        echo "WARNCLEAN $name"
    fi
    echo "CLEAN $name"
}
export -f score_one

if [ "${SCORE_SET:-}" = leak-check ]; then
    for m in tests/fixtures/*/requires.leak-check; do
        d=$(dirname "$m")
        if [ -f "$d/flags" ] && grep -qE -- '--enable=owned-(containers|sig)' "$d/flags"; then continue; fi
        echo "$d"
    done
else
    grep -lE -- '--enable=owned-sig' tests/fixtures/*/flags 2>/dev/null | xargs -n1 dirname
fi | { if [ -n "${SCORE_FILTER:-}" ]; then grep -E "$SCORE_FILTER"; else cat; fi; } \
    | LC_ALL=C sort > "$WORK/list"
total=$(wc -l < "$WORK/list" | tr -d ' ')

xargs -P "$JOBS" -I{} bash -c 'score_one "$@"' _ {} < "$WORK/list" | LC_ALL=C sort -k2 > "$WORK/results"
cat "$WORK/results"
echo
echo "owned-score: flags='${SCORE_FLAGS}' set=${SCORE_SET:-owned} fixtures=$total"
for c in CLEAN LEAK SILENT WARNCLEAN REFUSED UNSOUND TIMEOUT CCFAIL CCWARN; do
    printf '  %-8s %s\n' "$c" "$(grep -c "^$c " "$WORK/results")"
done
