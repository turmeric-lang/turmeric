#!/usr/bin/env bash
# owned-chain.sh -- every owned-sig measurement, in order, restartable.
#
# One run of this is "the chain" the plan's tables come from
# (docs/upcoming/owned-signatures-spike-plan.md).  It takes about 95 minutes
# on four cores, so it keeps a marker for every step that finished: run the
# same command again after an interruption and it carries on with the first
# step that has none.
#
# Usage:
#   bash tools/spike/owned-chain.sh --out DIR [options] [STEP...]
#
#   --out DIR      where logs, markers and each tool's output go (required)
#   --old TUR      the compiler to compare emitted C against (step `same`;
#                  without it that step is skipped and says so)
#   --matrix DIR   a directory of generated matrix programs for `same`
#   --seed N       the generator's seed for step `gen` (default 1)
#   --from STEP    run STEP and every step after it, done or not
#   --force        run every selected step again, done or not
#   --list         print each step and whether it is done, and stop
#
#   STEP...        run only these steps, done or not, in the chain's order.
#                  With no STEP and no --from: every step not yet done.
#
# Steps, in order:
#   same     emitted C of probes, fixtures and matrix against --old
#   probes   tools/spike/owned-probes.sh, four groups at once
#   gate     tools/spike/owned-sig-gate.sh
#   score    owned-score.sh on the owned programs
#   lcscore  owned-score.sh on the leak gate's fixtures
#   sites    owned-leak-sites.py on what score and lcscore found leaking
#   explain  owned-explain.sh
#   ported   owned-ported.sh
#   fsuite   the suite with the flag forced on, under ASan
#   leakcmp  owned-leak-compare.sh, flag on against flag off
#   run      tests/run.sh, no flag
#   flags    tests/run-flags.sh
#   gen      owned-fuzz.py, 300 programs of --seed
#
# DIR/chain.log is rebuilt from the steps' summaries after every step, so it
# always holds one section per finished step, in order.  DIR/compiler.sha
# pins the compiler the first step ran with: a later run with another
# build/tur stops, unless --force, so one log never mixes two compilers.
#
# Nothing else may build or run a suite while this does: the steps time
# fixtures against limits and read ./build/tur in place.
set -u
cd "$(dirname "$0")/../.." || exit 2

STEPS="same probes gate score lcscore sites explain ported fsuite leakcmp run flags gen"
OUT="" OLD="" MATRIX="" SEED=1 FROM="" FORCE=0 LIST=0 ONLY=""
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT="$2"; shift ;;
        --old) OLD="$2"; shift ;;
        --matrix) MATRIX="$2"; shift ;;
        --seed) SEED="$2"; shift ;;
        --from) FROM="$2"; shift ;;
        --force) FORCE=1 ;;
        --list) LIST=1 ;;
        -h|--help) sed -n '2,47p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*) echo "owned-chain: unknown option: $1" >&2; exit 2 ;;
        *) case " $STEPS " in
               *" $1 "*) ONLY="$ONLY $1" ;;
               *) echo "owned-chain: unknown step: $1 (steps: $STEPS)" >&2; exit 2 ;;
           esac ;;
    esac
    shift
done
[ -n "$OUT" ] || { echo "owned-chain: --out DIR is required" >&2; exit 2; }
if [ -n "$FROM" ]; then
    case " $STEPS " in *" $FROM "*) ;; *) echo "owned-chain: unknown step: $FROM" >&2; exit 2 ;; esac
fi
mkdir -p "$OUT/done" "$OUT/summary" || exit 2
W="$(cd "$OUT" && pwd)"
TUR=./build/tur

if [ "$LIST" = 1 ]; then
    for s in $STEPS; do
        if [ -f "$W/done/$s" ]; then echo "done     $s  ($(cat "$W/done/$s"))"
        else echo "pending  $s"; fi
    done
    exit 0
fi

[ -x "$TUR" ] || { echo "owned-chain: $TUR is not built" >&2; exit 2; }
SHA="$(sha256sum "$TUR" | cut -d' ' -f1)"
if [ -f "$W/compiler.sha" ] && [ "$(cat "$W/compiler.sha")" != "$SHA" ] && [ "$FORCE" = 0 ]; then
    echo "owned-chain: $TUR is not the compiler $OUT was started with." >&2
    echo "  Use a new --out for the new compiler, or --force to run on in this one." >&2
    exit 2
fi
echo "$SHA" > "$W/compiler.sha"

# Which steps this run takes.
want() {
    local s="$1"
    if [ -n "$ONLY" ]; then
        case " $ONLY " in *" $s "*) return 0 ;; *) return 1 ;; esac
    fi
    if [ -n "$FROM" ]; then
        local seen=0 t
        for t in $STEPS; do
            [ "$t" = "$FROM" ] && seen=1
            [ "$t" = "$s" ] && { [ "$seen" = 1 ]; return; }
        done
        return 1
    fi
    [ "$FORCE" = 1 ] || [ ! -f "$W/done/$s" ]
}

rebuild_log() {
    : > "$W/chain.log"
    local s
    for s in $STEPS; do
        [ -f "$W/done/$s" ] || continue
        echo "== $s ($(cat "$W/done/$s"))" >> "$W/chain.log"
        cat "$W/summary/$s" >> "$W/chain.log" 2>/dev/null
    done
}

counts='^\s+(CLEAN|LEAK|SILENT|WARNCLEAN|REFUSED|UNSOUND|TIMEOUT|CCFAIL)'

step_same() {
    if [ -z "$OLD" ]; then echo "skipped: no --old compiler given"; return 0; fi
    rm -rf "${W:?}/diff"
    OUT="$W/diff" IGNORE_TEMP_NUMBERS=1 JOBS=4 bash tools/spike/owned-same.sh "$OLD" "$TUR" \
        tools/spike/probes tests/fixtures ${MATRIX:+"$MATRIX"} > "$W/same.log" 2>&1
    tail -1 "$W/same.log"
}
step_probes() {
    PROBES='*[012]' bash tools/spike/owned-probes.sh > "$W/p1.log" 2>&1 &
    PROBES='*[345]' bash tools/spike/owned-probes.sh > "$W/p2.log" 2>&1 &
    PROBES='*[67]' bash tools/spike/owned-probes.sh > "$W/p3.log" 2>&1 &
    PROBES='*[!0-7]' bash tools/spike/owned-probes.sh > "$W/p4.log" 2>&1 &
    wait
    tail -qn 1 "$W"/p[1234].log
    grep -h "PROBE FAIL" "$W"/p[1234].log
    # every probe that leaks with no warning has its row in
    # docs/reported/owned-sig-silent-leaks.md, and every leaking probe says
    # whether its build warns
    bash tools/spike/owned-leak-table.sh --check
}
step_gate() {
    bash tools/spike/owned-sig-gate.sh > "$W/gate.log" 2>&1
    tail -1 "$W/gate.log"; grep "^FAIL" "$W/gate.log"; return 0
}
step_score() {
    rm -rf "${W:?}/score"
    SCORE_OUT="$W/score" bash tools/spike/owned-score.sh --enable=owned-sig > "$W/score.log" 2>&1
    grep -E "$counts" "$W/score.log"
}
step_lcscore() {
    rm -rf "${W:?}/lc"
    SCORE_SET=leak-check SCORE_OUT="$W/lc" bash tools/spike/owned-score.sh --enable=owned-sig > "$W/lc.log" 2>&1
    grep -E "$counts" "$W/lc.log"
}
step_sites() {
    if [ ! -f "$W/score/results" ] || [ ! -f "$W/lc/results" ]; then
        echo "not run: steps score and lcscore have to be done first"; return 1
    fi
    local F
    rm -rf "${W:?}/sites-owned" "${W:?}/sites-lc"
    F="/($(grep '^LEAK' "$W/score/results" | awk '{print $2}' | paste -sd'|'))\$"
    SCORE_STACKS=1 SCORE_FILTER="$F" SCORE_OUT="$W/sites-owned" \
        bash tools/spike/owned-score.sh --enable=owned-sig > "$W/sites-owned.log" 2>&1
    F="/($(grep '^LEAK' "$W/lc/results" | awk '{print $2}' | paste -sd'|'))\$"
    SCORE_STACKS=1 SCORE_SET=leak-check SCORE_FILTER="$F" SCORE_OUT="$W/sites-lc" \
        bash tools/spike/owned-score.sh --enable=owned-sig > "$W/sites-lc.log" 2>&1
    python3 tools/spike/owned-leak-sites.py "$W/sites-owned" > "$W/sites-owned.txt" 2>&1
    python3 tools/spike/owned-leak-sites.py "$W/sites-lc" > "$W/sites-lc.txt" 2>&1
    tail -1 "$W/sites-owned.txt"; tail -1 "$W/sites-lc.txt"
}
step_explain() {
    bash tools/spike/owned-explain.sh > "$W/explain.log" 2>&1
    tail -1 "$W/explain.log"
}
step_ported() {
    bash tools/spike/owned-ported.sh > "$W/ported.log" 2>&1
    echo "ported rc=$? clean=$(grep -c CLEAN "$W/ported.log")"
}
step_fsuite() {
    rm -rf "${W:?}/fsuite"
    SUITE_OUT="$W/fsuite" bash tools/spike/owned-suite.sh --enable=owned-sig --asan > "$W/fsuite.log" 2>&1
    grep -E '^\s+(PASS|REFUSED|WRONG|BUILD|SNAPSHOT)|owned-suite: [0-9]|of WRONG' "$W/fsuite.log"
}
step_leakcmp() {
    rm -rf "${W:?}/leakcmp"
    CMP_OUT="$W/leakcmp" bash tools/spike/owned-leak-compare.sh > "$W/leakcmp.log" 2>&1
    grep -E '^(MORE|ERRON|ERROFF) |^  [A-Z]' "$W/leakcmp.log"
}
step_run() {
    bash tests/run.sh > "$W/run.log" 2>&1
    tail -1 "$W/run.log"; grep "^FAIL" "$W/run.log" | head -20; return 0
}
step_flags() {
    ASAN_OPTIONS=detect_leaks=0 bash tests/run-flags.sh > "$W/flags.log" 2>&1
    tail -1 "$W/flags.log"
}
step_gen() {
    rm -rf "${W:?}/gen"
    python3 tools/spike/owned-fuzz.py --n 300 --seed "$SEED" --jobs 4 --save-dir "$W/gen" > "$W/gen.log" 2>&1
    tail -1 "$W/gen.log"
    echo "lines that say UNSOUND or WRONG: $(grep -c 'UNSOUND\|WRONG' "$W/gen.log")"
}

ran=0
for s in $STEPS; do
    want "$s" || continue
    rm -f "$W/done/$s"
    rebuild_log
    echo "owned-chain: $s started $(date -u +%H:%M:%S)" >&2
    t0=$(date +%s)
    if "step_$s" > "$W/summary/$s" 2>&1; then
        echo "finished $(date -u +%H:%M:%S), $(( $(date +%s) - t0 )) s" > "$W/done/$s"
    else
        echo "owned-chain: step $s did not finish; see $W/summary/$s" >&2
        rebuild_log
        exit 1
    fi
    # (the compiler must not have been rebuilt under the step)
    if [ "$(sha256sum "$TUR" | cut -d' ' -f1)" != "$SHA" ]; then
        rm -f "$W/done/$s"
        echo "owned-chain: $TUR changed while step $s ran; its result is discarded" >&2
        rebuild_log
        exit 1
    fi
    ran=$((ran + 1))
    rebuild_log
done
rebuild_log
[ "$ran" = 0 ] && echo "owned-chain: nothing to do: every selected step is done (--force runs them again)" >&2
cat "$W/chain.log"
