#!/usr/bin/env bash
# tools/spike/owned-reports.sh -- the open reports that named owned-containers,
# run two ways: with no flag, and with --enable=owned-sig, which replaced it
# (owned-signatures-spike-plan, item 9 step 4: "settle each report under the
# flag that survives").  Until 2027-01-01, when owned-containers was removed,
# there was a third column for it.
#
# Two sets of programs:
#   tools/spike/reports/<report>.<n>.tur   a repro written from the report
#   tools/spike/reports/fixtures.txt       "<report> <fixture>": every fixture
#                                          the report names
# Each program is built under AddressSanitizer as tests/run-leak-check.sh
# builds it, with none of the fixture's own flags, and run:
#   clean        ran, LeakSanitizer silent
#   leak:<N>     ran, N bytes leaked
#   refused      the flag's refusal (TUR-E0724)
#   build-error  did not build for another reason (some fixtures need a flag
#                of their own, and do not build without it)
#   UNSOUND      a memory error or a crash
# A line also carries the TUR-W07xx warnings of the owned-sig build, and
# OUTPUT-DIFFERS when a build that ran printed something else than the
# no-flag build.
#
# usage: bash tools/spike/owned-reports.sh [pattern]     (a grep -E on the name)
# env:   TUR (default ./build/tur), JOBS (default 4), REPORTS_OUT (a directory
#        for logs; default a new temp dir, kept and named at the end)
set -u
cd "$(dirname "$0")/../.."
export TUR="${TUR:-./build/tur}"
export OUT="${REPORTS_OUT:-$(mktemp -d)}"
mkdir -p "$OUT"
export TUR_NO_GLOBAL_SPICES=1 TUR_RUNTIME=source
export RCC="-O1 -g -std=c99 -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src"

one() {
    local f=$1 n mode fl v w diff=""
    n=$(basename "$f" .tur)
    [ "$n" = input ] && n=$(basename "$(dirname "$f")")
    for mode in base sig; do
        fl=""
        [ $mode = sig ] && fl="--enable=owned-sig"
        if ! TUR_CC_FLAGS="$RCC" "$TUR" $fl build "$f" -o "$OUT/$n.$mode.bin" > "$OUT/$n.$mode.build" 2>&1; then
            if grep -q 'TUR-E0724' "$OUT/$n.$mode.build"; then v=refused; else v=build-error; fi
        elif ASAN_OPTIONS=detect_leaks=1:exitcode=23 LSAN_OPTIONS=use_stacks=0:use_registers=0 \
                 timeout 60 "$OUT/$n.$mode.bin" > /dev/null 2> "$OUT/$n.$mode.err"; then
            v=clean
        elif grep -q 'LeakSanitizer' "$OUT/$n.$mode.err"; then
            v="leak:$(grep -o 'SUMMARY.*' "$OUT/$n.$mode.err" | grep -oE '[0-9]+ byte' | head -1 | tr -d ' byte')"
        else
            v=UNSOUND
        fi
        echo "$v" > "$OUT/$n.$mode.verdict"
        # (a leak report ends the process before its output is written: the
        # answer is read from a second run without it)
        if [ -x "$OUT/$n.$mode.bin" ] && [ "$v" != UNSOUND ]; then
            ASAN_OPTIONS=detect_leaks=0 timeout 60 "$OUT/$n.$mode.bin" > "$OUT/$n.$mode.out" 2>/dev/null
        fi
    done
    w=$(grep -oE 'TUR-W07[0-9]+' "$OUT/$n.sig.build" | sort -u | tr '\n' ' ')
    for mode in sig; do
        if [ -f "$OUT/$n.base.out" ] && [ -f "$OUT/$n.$mode.out" ] && ! cmp -s "$OUT/$n.base.out" "$OUT/$n.$mode.out"; then
            diff="$diff OUTPUT-DIFFERS($mode)"
        fi
    done
    printf '%-62s none=%-12s owned-sig=%-12s %s%s\n' "$n" \
        "$(cat "$OUT/$n.base.verdict")" "$(cat "$OUT/$n.sig.verdict")" "$w" "$diff"
}
export -f one

{
    ls tools/spike/reports/*.tur
    cut -d' ' -f2 tools/spike/reports/fixtures.txt | sort -u | while read -r fx; do
        if [ -f "tests/fixtures/$fx/input.tur" ]; then echo "tests/fixtures/$fx/input.tur"
        elif [ -f "tests/fixtures/$fx/$fx.tur" ]; then echo "tests/fixtures/$fx/$fx.tur"
        # (one that owned-sig refuses is an error fixture since 2027-01-01)
        elif [ -f "tests/fixtures/errors/$fx/input.tur" ]; then echo "tests/fixtures/errors/$fx/input.tur"; fi
    done
} | { if [ $# -gt 0 ]; then grep -E "$1"; else cat; fi; } > "$OUT/list"

xargs -P "${JOBS:-4}" -I{} bash -c 'one "$@"' _ {} < "$OUT/list" | LC_ALL=C sort > "$OUT/table"
cat "$OUT/table"
echo
echo "owned-reports: $(wc -l < "$OUT/table" | tr -d ' ') programs; none / owned-sig:"
sed -E 's/leak:[0-9]+/leak/g' "$OUT/table" | awk '{print $2, $3, $4}' | sort | uniq -c | sort -rn
echo "logs: $OUT"
