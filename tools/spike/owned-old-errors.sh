#!/bin/bash
# owned-old-errors.sh [NAME-REGEX]
#
# The error fixtures written for --enable=owned-containers
# (tests/fixtures/errors/*/flags names it) are programs that flag refuses
# because they would read or free memory twice.  This runs each one under
# --enable=owned-sig and with no flag:
#
#   REFUSED   tur does not build it (the error codes follow)
#   CLEAN     builds; runs under ASan with no report
#   LEAK      builds; LeakSanitizer reports N bytes
#   UNSOUND   builds; ASan/UBSan reports a use of freed memory or the like
#
# One line per fixture: name, verdict with owned-sig, verdict with no flag.
# A fixture that is UNSOUND with owned-sig and not with no flag is a hole
# of the pass.  docs/reported/owned-sig-accepts-programs-that-read-freed-memory.md
#
# JOBS=N (default 4).  Needs ./build/tur and build/src/libturi.a.
set -u
here=$(cd "$(dirname "$0")/../.." && pwd)
cd "$here" || exit 2
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
one() {
    local d=$1 mode=$2 n fl
    n=$(basename "$d")
    if [ "$mode" = sig ]; then fl=$(sed 's/--enable=owned-containers/--enable=owned-sig/g' "$d/flags" | tr '\n' ' ')
    else fl=$(sed 's/--enable=owned-containers//g' "$d/flags" | tr '\n' ' '); fi
    # shellcheck disable=SC2086
    if ! TUR_NO_GLOBAL_SPICES=1 ASAN_OPTIONS=detect_leaks=0 ./build/tur $fl emit-c "$d/input.tur" \
            > "$O/$n.$mode.c" 2> "$O/$n.$mode.cerr"; then
        printf 'REFUSED(%s)' "$(grep -o 'TUR-E[0-9]*' "$O/$n.$mode.cerr" | sort -u | tr '\n' ',' | sed 's/,$//')"
        return
    fi
    if ! cc -O0 -g -std=c99 -fno-strict-aliasing -fno-omit-frame-pointer -fsanitize=address,undefined -w \
            "$O/$n.$mode.c" -o "$O/$n.$mode.bin" -Lbuild/src -lturi -lm -lpthread 2> /dev/null; then
        printf 'CC-FAILED'; return
    fi
    ASAN_OPTIONS=detect_leaks=1 timeout 20 "$O/$n.$mode.bin" > /dev/null 2> "$O/$n.$mode.err"
    local bad
    bad=$(grep -o 'heap-use-after-free\|double-free\|heap-buffer-overflow\|stack-use-after[a-z-]*\|SEGV\|runtime error' \
            "$O/$n.$mode.err" | head -1)
    if [ -n "$bad" ]; then printf 'UNSOUND(%s)' "$bad"
    elif grep -q LeakSanitizer "$O/$n.$mode.err"; then
        printf 'LEAK(%s)' "$(grep -o 'SUMMARY: AddressSanitizer: [0-9]* byte' "$O/$n.$mode.err" | grep -o '[0-9]*')"
    else printf 'CLEAN'; fi
    rm -f "$O/$n.$mode.bin"
}
row() { printf '%s\t%s\t%s\n' "$(basename "$1")" "$(one "$1" sig)" "$(one "$1" none)"; }
export -f one row
export O
grep -l -- 'owned-containers' tests/fixtures/errors/*/flags | xargs -n1 dirname \
    | { if [ $# -gt 0 ]; then grep -E -- "$1"; else cat; fi; } \
    | xargs -P "${JOBS:-4}" -I{} bash -c 'row "$1"' _ {} | sort > "$O/table"
cat "$O/table"
awk -F'\t' '{s=$2; sub(/\(.*/, "", s); n=$3; sub(/\(.*/, "", n); c[s" with owned-sig, "n" with no flag"]++}
            END {for (k in c) printf "owned-old-errors: %4d  %s\n", c[k], k}' "$O/table" | sort -k3 >&2
if awk -F'\t' '$2 ~ /^UNSOUND/ && $3 !~ /^UNSOUND/ {f=1} END {exit !f}' "$O/table"; then exit 1; fi
