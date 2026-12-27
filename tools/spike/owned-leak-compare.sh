#!/usr/bin/env bash
# tools/spike/owned-leak-compare.sh -- leaked bytes, flag on against flag
# off, over the whole fixture suite.
#
# The leak gate's fixtures (owned-score.sh, SCORE_SET=leak-check) are the
# ones the suite holds leak-free, and the forced-on suite (owned-suite.sh)
# compares output and memory errors with leak detection off.  So an
# ordinary fixture that leaks with no flag and leaks MORE with the flag was
# in no check: two were found by accident (step 8, sixteenth part).  This
# builds every ordinary fixture with the flag under AddressSanitizer, runs
# it with LeakSanitizer, and for each that leaks builds and runs it again
# with no flag.  One line a fixture:
#
#   CLEAN    nothing leaked with the flag
#   MORE     leaks more bytes with the flag than with none
#   SAME     the same bytes
#   LESS     fewer
#   NOBUILD  did not build with the flag (a refusal, mostly)
#   ERRON    another AddressSanitizer report with the flag
#   ERROFF   it leaks with the flag and has another report with none
#   TIMEOUT  the 30 s limit
#
# A run is a leak measurement only: the output is not compared (the fixture
# may want an exit code or a stderr this does not check), and both builds
# are run the same way, with the fixture's run.args and input.stdin.
#
# usage:  bash tools/spike/owned-leak-compare.sh [--enable=<flag>]   (default owned-sig)
# env:    TUR (default ./build/tur), JOBS (default 4), CMP_OUT (a directory
#         that keeps results and logs; default a temp dir, removed),
#         CMP_FILTER (a grep -E pattern on the fixture name)
set -u
cd "$(dirname "$0")/../.."
TUR="${TUR:-./build/tur}"
[ -x "$TUR" ] || { echo "owned-leak-compare: $TUR not built" >&2; exit 2; }
TUR="$(cd "$(dirname "$TUR")" && pwd)/$(basename "$TUR")"
export TUR
export CMP_FLAG="${1:---enable=owned-sig}"
JOBS="${JOBS:-4}"
if [ -n "${CMP_OUT:-}" ]; then
    WORK="$CMP_OUT"; mkdir -p "$WORK"
else
    WORK="$(mktemp -d)"; trap 'rm -rf "${WORK:?}"' EXIT
fi
export WORK
export TUR_NO_GLOBAL_SPICES=1
export TUR_RUNTIME="${TUR_RUNTIME:-source}"
export CMP_CC_FLAGS="-O1 -g -std=c99 -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src"

# run_one EXE DIR TAG: prints "clean", "leak BYTES ALLOCS", "err WHAT" or
# "timeout".
run_one() {
    local exe="$1" dir="$2" err="$3" rc sum
    local -a args=()
    if [ -f "$dir/run.args" ]; then
        while IFS= read -r a || [ -n "$a" ]; do
            [ -z "$a" ] && continue
            args+=("$a")
        done < "$dir/run.args"
    fi
    local in=/dev/null
    [ -f "$dir/input.stdin" ] && in="$dir/input.stdin"
    ASAN_OPTIONS="detect_leaks=1:exitcode=23" LSAN_OPTIONS="use_stacks=0:use_registers=0" \
        timeout 30 "$exe" "${args[@]}" < "$in" > /dev/null 2> "$err"
    rc=$?
    if [ "$rc" -eq 124 ]; then echo timeout; return; fi
    sum="$(grep -m1 'SUMMARY: AddressSanitizer' "$err")"
    case "$sum" in
        "") echo clean ;;
        *"leaked in"*) echo "leak $(echo "$sum" | grep -oE '[0-9]+ byte' | grep -oE '[0-9]+') $(echo "$sum" | grep -oE '[0-9]+ allocation' | grep -oE '[0-9]+')" ;;
        *) echo "err $(echo "$sum" | sed 's/SUMMARY: AddressSanitizer: //' | cut -d' ' -f1)" ;;
    esac
}

cmp_one() {
    local dir="$1" name input flags gc=1 first="" on off
    name="$(basename "$dir")"
    input="$dir/input.tur"; [ -f "$input" ] || input="$dir/$name.tur"
    flags=""
    [ -f "$dir/flags" ] && flags="$(tr '\n' ' ' < "$dir/flags")"
    IFS= read -r first < "$input" || true
    [[ "$first" == "#lang saffron"* ]] && gc=0
    # shellcheck disable=SC2086
    if ! TUR_SAFFRON_GC="$gc" TUR_CC_FLAGS="$CMP_CC_FLAGS" "$TUR" $flags $CMP_FLAG build "$input" \
            -o "$WORK/$name.on" > "$WORK/$name.on.build" 2>&1; then
        echo "NOBUILD $name"
        return
    fi
    on="$(run_one "$WORK/$name.on" "$dir" "$WORK/$name.on.err")"
    rm -f "$WORK/$name.on"
    case "$on" in
        clean) echo "CLEAN $name"; return ;;
        timeout) echo "TIMEOUT $name"; return ;;
        err*) echo "ERRON $name ${on#err }"; return ;;
    esac
    # shellcheck disable=SC2086
    if ! TUR_SAFFRON_GC="$gc" TUR_CC_FLAGS="$CMP_CC_FLAGS" "$TUR" $flags build "$input" \
            -o "$WORK/$name.off" > "$WORK/$name.off.build" 2>&1; then
        echo "MORE $name on=${on#leak } off=(does not build)"
        return
    fi
    off="$(run_one "$WORK/$name.off" "$dir" "$WORK/$name.off.err")"
    rm -f "$WORK/$name.off"
    local nb ob=0
    nb="$(echo "$on" | cut -d' ' -f2)"
    case "$off" in
        clean) ob=0 ;;
        leak*) ob="$(echo "$off" | cut -d' ' -f2)" ;;
        timeout) echo "TIMEOUT $name (no flag)"; return ;;
        err*) echo "ERROFF $name on=$nb off=${off#err }"; return ;;
    esac
    if [ "$nb" -gt "$ob" ]; then echo "MORE $name on=$nb off=$ob"
    elif [ "$nb" -eq "$ob" ]; then echo "SAME $name $nb"
    else echo "LESS $name on=$nb off=$ob"; fi
}
export -f run_one cmp_one

for d in tests/fixtures/*/; do
    d="${d%/}"; n="$(basename "$d")"
    [ -f "$d/input.tur" ] || [ -f "$d/$n.tur" ] || continue
    [ -f "$d/flags" ] && grep -qE -- '--enable=owned-(containers|sig)' "$d/flags" && continue
    [ -f "$d/hook.sh" ] && continue
    skip=0
    for m in dedicated-runner interp-only interp tsan stress; do
        [ -f "$d/requires.$m" ] && skip=1
    done
    [ "$skip" = 1 ] && continue
    [ -f "$d/requires.spices" ] && [ ! -d ../turmeric-spices ] && continue
    echo "$d"
done | { if [ -n "${CMP_FILTER:-}" ]; then grep -E "$CMP_FILTER"; else cat; fi; } > "$WORK/list"

xargs -P "$JOBS" -I{} bash -c 'cmp_one "$@"' _ {} < "$WORK/list" | LC_ALL=C sort -k2 > "$WORK/results"
grep -E '^(MORE|ERRON|ERROFF|TIMEOUT) ' "$WORK/results"
echo
echo "owned-leak-compare: flag='$CMP_FLAG' fixtures=$(wc -l < "$WORK/list" | tr -d ' ')"
for c in CLEAN SAME LESS MORE NOBUILD ERRON ERROFF TIMEOUT; do
    printf '  %-8s %s\n' "$c" "$(grep -c "^$c " "$WORK/results")"
done
