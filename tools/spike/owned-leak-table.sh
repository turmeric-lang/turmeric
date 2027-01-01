#!/usr/bin/env bash
# owned-leak-table.sh -- what every leaking probe leaks, with the flag and
# without, and whether the build says so.
#
# For each tools/spike/probes/*.tur that starts `;; expect: leak` (or each
# file named on the command line) this builds the program twice, with
# --enable=owned-sig and with no flag, runs both under LeakSanitizer, and
# prints one tab-separated line:
#
#   name  bytes-with-flag  bytes-without  less|same|more|n/a  warnings|none
#
# `n/a` is a program the flag-off build does not build or does not finish.
# `warnings` are the "this is kept, not freed" codes the flag-on build
# printed (TUR-W0721, TUR-W0725..W0733), joined by `,`; `none` is a SILENT
# leak.  docs/reported/owned-sig-silent-leaks.md is the list of those, and
# `--check` fails when a silent-leak probe (`;; warns: none`) has no row
# there.  A probe whose build warns of something else than its leak (a
# TUR-W0733 that names a helper, say) carries a
# `;; warning-not-about-the-leak: <why>` line and is held to the list too.
#
#   bash tools/spike/owned-leak-table.sh [-j N] [FILE...]   measure
#   bash tools/spike/owned-leak-table.sh --check            every silent leak is listed
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
TUR=${TUR:-$root/build/tur}
list=$root/docs/reported/owned-sig-silent-leaks.md

if [ "${1:-}" = "--check" ]; then
    bad=0; n=0
    for f in "$here"/probes/*.tur; do
        [ "$(sed -n '1s/^;; expect: //p' "$f")" = leak ] || continue
        name=$(basename "$f" .tur)
        w=$(sed -n 's/^;; warns: //p' "$f" | head -1)
        if [ -z "$w" ]; then
            echo "owned-leak-table: $name leaks and has no \`;; warns:\` line (say \`none\` or the code)"
            bad=$((bad + 1)); continue
        fi
        # (a warning that is not about the leak leaves the leak silent: the
        # probe says so on a `;; warning-not-about-the-leak:` line)
        [ "$w" = none ] || grep -q '^;; warning-not-about-the-leak:' "$f" || continue
        n=$((n + 1))
        if ! grep -qE "^\| \`$name\` " "$list"; then
            echo "owned-leak-table: $name is a silent leak with no row in ${list#"$root"/}"
            bad=$((bad + 1))
        fi
    done
    # (and no row for a probe that is no longer one)
    while IFS= read -r name; do
        f="$here/probes/$name.tur"
        if [ ! -f "$f" ] || [ "$(sed -n '1s/^;; expect: //p' "$f")" != leak ] ||
           { [ "$(sed -n 's/^;; warns: //p' "$f" | head -1)" != none ] &&
             ! grep -q '^;; warning-not-about-the-leak:' "$f"; }; then
            echo "owned-leak-table: ${list#"$root"/} lists $name, which is not a silent-leak probe: delete the row"
            bad=$((bad + 1))
        fi
    done < <(sed -n 's/^| `\([a-z][a-z0-9]*\)` .*/\1/p' "$list")
    echo "owned-leak-table: $n silent-leak probes, $bad not in step with the list"
    [ "$bad" -eq 0 ]; exit
fi

jobs=4
if [ "${1:-}" = "-j" ]; then jobs=$2; shift 2; fi

one() {   # one FILE -> a line on stdout
    local f=$1 name tmp on off w rel
    name=$(basename "$f" .tur)
    tmp=$(mktemp -d)
    measure() {   # measure TAG [flag] -> bytes, or n/a
        local tag=$1; shift
        if ! TUR_NO_GLOBAL_SPICES=1 TUR_RUNTIME=source \
             TUR_CC_FLAGS="-O1 -g -std=c99 -Wall -Wfloat-conversion -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src" \
             "$TUR" "$@" build "$f" -o "$tmp/$tag.bin" >"$tmp/$tag.build" 2>&1; then
            echo n/a; return
        fi
        ASAN_OPTIONS=detect_leaks=1:exitcode=23 LSAN_OPTIONS=use_stacks=0:use_registers=0 \
            timeout 60 "$tmp/$tag.bin" >/dev/null 2>"$tmp/$tag.err"
        local rc=$?
        if [ $rc -eq 0 ]; then echo 0
        elif grep -q 'LeakSanitizer' "$tmp/$tag.err"; then
            sed -n 's/^SUMMARY: AddressSanitizer: \([0-9]*\) byte(s) leaked.*/\1/p' "$tmp/$tag.err" | head -1
        else echo n/a; fi
    }
    # (one after the other: both builds write the same file under /tmp/tur-build)
    on=$(measure on --enable=owned-sig)
    off=$(measure off)
    w=$(grep -oE 'warning \[TUR-W07(2[156789]|3[0123])\]' "$tmp/on.build" 2>/dev/null |
        sed 's/warning \[//; s/\]//' | sort -u | paste -sd, -)
    if [ "$on" = n/a ] || [ "$off" = n/a ]; then rel=n/a
    elif [ "$on" -lt "$off" ]; then rel=less
    elif [ "$on" -gt "$off" ]; then rel=more
    else rel=same; fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$name" "$on" "$off" "$rel" "${w:-none}"
    rm -rf "${tmp:?}"
}
export -f one
export TUR

if [ $# -gt 0 ]; then files=("$@")
else
    files=()
    for f in "$here"/probes/*.tur; do
        [ "$(sed -n '1s/^;; expect: //p' "$f")" = leak ] && files+=("$f")
    done
fi
printf '%s\n' "${files[@]}" | xargs -P "$jobs" -I{} bash -c 'one "$1"' _ {} | sort
