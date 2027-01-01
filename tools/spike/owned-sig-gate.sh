#!/usr/bin/env bash
# owned-sig-gate.sh -- the leak gate, on the owned-sig fixtures only.
#
# tests/run-leak-check.sh holds every fixture that carries
# `requires.leak-check`, one after another, and takes over half an hour.
# tools/spike/owned-score.sh leaves out a fixture whose own flags name an
# ownership experiment.  So the `tests/fixtures/owned-sig-*` fixtures -- the
# ones that pin what the flag fixed -- were in neither of the checks a slice
# is measured with, and a merge made one of them leak with nothing showing it
# (step 8, fourteenth part).  This runs the gate's recipe on those fixtures,
# four at a time: the fixture's own flags, the runtime compiled in, ASan, and
# LeakSanitizer with the stack and registers left out of its roots.
#
#   bash tools/spike/owned-sig-gate.sh            # ./build/tur
#   TUR=build/tur-step8n bash tools/spike/owned-sig-gate.sh
#   GATE_FILTER='curried' bash tools/spike/owned-sig-gate.sh
#
# A line per fixture: PASS, or FAIL with the reason (build, a leak, another
# AddressSanitizer report, a different output, a time limit).  Exit 1 on any
# FAIL.
set -u
cd "$(dirname "$0")/../.."
TUR="${TUR:-./build/tur}"
TUR="$(cd "$(dirname "$TUR")" && pwd)/$(basename "$TUR")"
JOBS="${JOBS:-4}"
WORK="$(mktemp -d)"
trap 'rm -rf "${WORK:?}"' EXIT
export TUR WORK
export TUR_NO_GLOBAL_SPICES=1
export TUR_RUNTIME="${TUR_RUNTIME:-source}"
export TUR_CC_FLAGS="-O1 -g -std=c99 -Wall -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src"

one() {
    local dir="$1" name flags rc summary
    name="$(basename "$dir")"
    flags=""
    [ -f "$dir/flags" ] && flags="$(cat "$dir/flags")"
    if ! "$TUR" $flags build "$dir/input.tur" -o "$WORK/$name" > "$WORK/$name.build" 2>&1; then
        echo "FAIL $name -- build failed: $(grep -m1 -E 'error|TUR-E' "$WORK/$name.build")"
        return
    fi
    ASAN_OPTIONS="detect_leaks=1:exitcode=23" LSAN_OPTIONS="use_stacks=0:use_registers=0" \
        timeout 60 "$WORK/$name" > "$WORK/$name.out" 2> "$WORK/$name.err"
    rc=$?
    if [ "$rc" -eq 124 ]; then echo "FAIL $name -- timed out (>60s)"; return; fi
    if [ "$rc" -eq 23 ]; then
        summary="$(grep -m1 'SUMMARY: AddressSanitizer' "$WORK/$name.err" || echo 'AddressSanitizer report')"
        echo "FAIL $name -- $summary"
        return
    fi
    if [ -f "$dir/expected.stdout" ] && ! cmp -s "$WORK/$name.out" "$dir/expected.stdout"; then
        echo "FAIL $name -- stdout mismatch under ASan"
        return
    fi
    echo "PASS $name"
}
export -f one

# (a fixture with no `requires.leak-check` pins an answer or a warning of a
# program that leaks -- owned-sig-unchecked-fn-warned -- and is named, not
# held: tests/run.sh checks what it prints)
: > "$WORK/held"; : > "$WORK/notheld"
for d in tests/fixtures/owned-sig-*/; do
    d="${d%/}"
    grep -qE "${GATE_FILTER:-.}" <<< "$d" || continue
    if [ -f "$d/requires.leak-check" ]; then echo "$d" >> "$WORK/held"
    else echo "SKIP $(basename "$d") -- no requires.leak-check" >> "$WORK/notheld"; fi
done
xargs -P "$JOBS" -I{} bash -c 'one {}' < "$WORK/held" | sort > "$WORK/lines"
cat "$WORK/lines" "$WORK/notheld"
pass=$(grep -c '^PASS' "$WORK/lines"); fail=$(grep -c '^FAIL' "$WORK/lines")
skip=$(wc -l < "$WORK/notheld" | tr -d ' ')
echo "owned-sig-gate: $pass passed, $fail failed, $skip not held"
[ "$fail" -eq 0 ]
