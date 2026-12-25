#!/usr/bin/env bash
# owned-same.sh -- do two builds of the compiler emit the same C, and say the
# same things, for a set of programs?
#
# For a change to the owned-sig pass that must change no verdict (a speed-up,
# a refactoring): every program is run through `emit-c` with the flag by an
# old `tur` and a new one, and the C and the diagnostics are compared byte
# for byte.  A refusal, a warning or a free placed elsewhere all show.
#
#   bash tools/spike/owned-same.sh OLD-TUR NEW-TUR FILE-OR-DIR... [--enable=owned-sig]
#
# A directory stands for every *.tur under it.  Prints one `DIFF path` line
# per program that differs and a count; exits 1 if any does.  JOBS=<n> sets
# the parallelism (default: the number of cores).  OUT=<dir> keeps the two
# outputs of each differing program.
# IGNORE_HELP=1 leaves the help line under a TUR-E0724 error out of the
# comparison (for a change that adds or rewords only that line).
# IGNORE_TEMP_NUMBERS=1 leaves the numbers in the names of hidden locals out
# of it (for a change that declares one more helper function).
#
# Both binaries must sit in a build directory (they find the stdlib from
# where they are): keep the old one as build/tur-old before rebuilding.
set -u
old=$1; new=$2; shift 2
flag=--enable=owned-sig
paths=()
for a in "$@"; do
    case $a in --enable=*) flag=$a ;; *) paths+=("$a") ;; esac
done
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for p in "${paths[@]}"; do
    if [ -d "$p" ]; then find "$p" -name '*.tur' | sort; else echo "$p"; fi
done > "$tmp/list"
n=$(wc -l < "$tmp/list")
one() {
    f=$1
    k=$(printf '%s' "$f" | cksum | cut -d' ' -f1)
    TUR_NO_GLOBAL_SPICES=1 "$OLD" "$FLAG" emit-c "$f" > "$TMP/$k.oc" 2> "$TMP/$k.oe"; orc=$?
    TUR_NO_GLOBAL_SPICES=1 "$NEW" "$FLAG" emit-c "$f" > "$TMP/$k.nc" 2> "$TMP/$k.ne"; nrc=$?
    # (IGNORE_HELP=1: the TUR-E0724 help line, which one build may print and
    # the other not, is left out of the comparison)
    if [ -n "${IGNORE_HELP:-}" ]; then
        for e in "$TMP/$k.oe" "$TMP/$k.ne"; do
            grep -v ': help: .*(`tur explain TUR-E0724 [a-z-]*`)$' "$e" > "$e.t"; mv "$e.t" "$e"
        done
    fi
    # (IGNORE_TEMP_NUMBERS=1: the numbers in the names of hidden locals,
    # `_un_unosig_unt28_29`, `_un_unov_uncs_un0_35`, `__osig_sb57`, are left out of the
    # comparison -- for a change that declares one more helper, which
    # shifts every number after it)
    if [ -n "${IGNORE_TEMP_NUMBERS:-}" ]; then
        for c in "$TMP/$k.oc" "$TMP/$k.nc"; do
            sed -E 's/(_un_unosig_un[a-z]+)[0-9]+_[0-9]+/\1N/g; s/\b(_un(_[A-Za-z0-9]+)*)_[0-9]+\b/\1_N/g; s/\b(__osig_[a-z]+_?)[0-9]+\b/\1N/g' \
                "$c" > "$c.t"; mv "$c.t" "$c"
        done
    fi
    if [ $orc -ne $nrc ] || ! cmp -s "$TMP/$k.oc" "$TMP/$k.nc" || ! cmp -s "$TMP/$k.oe" "$TMP/$k.ne"; then
        echo "DIFF $f"
        if [ -n "${OUT:-}" ]; then mkdir -p "$OUT"; cp "$TMP/$k".?? "$OUT"/; fi
    fi
    if grep -q 'TUR-E0724' "$TMP/$k.ne"; then echo "REFUSED $f"; fi
    rm -f "$TMP/$k.oc" "$TMP/$k.oe" "$TMP/$k.nc" "$TMP/$k.ne"
}
export -f one
export OLD=$old NEW=$new FLAG=$flag TMP=$tmp
xargs -P "${JOBS:-$(nproc)}" -I{} bash -c 'one "$1"' _ {} < "$tmp/list" > "$tmp/res"
d=$(grep -c '^DIFF ' "$tmp/res")
r=$(grep -c '^REFUSED ' "$tmp/res")
grep '^DIFF ' "$tmp/res" | sort
echo "owned-same: $n programs, $d differ ($r refused by the new build)"
[ "$d" -eq 0 ]
