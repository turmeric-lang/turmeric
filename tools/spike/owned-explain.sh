#!/usr/bin/env bash
# owned-explain.sh -- are the examples `tur explain TUR-E0724 <topic>` shows
# true?
#
# tools/spike/explain/ holds, per topic, the program the entry shows refused
# and the rewrite it says is accepted:
#
#   <topic>.refused.tur    first line `;; refused: <message>`: the compiler
#                          must reject it with TUR-E0724 and that message
#   <topic>.accepted.tur   first line `;; prints: <output>`: it must build
#                          with the flag, run under AddressSanitizer with no
#                          error and no leak, and print that (lines joined by
#                          one space)
#
# A topic may have more pairs: <topic>-2.refused.tur and so on.
#
#   bash tools/spike/owned-explain.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
TUR=${TUR:-$root/build/tur}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ok=0; bad=0
for f in "$here"/explain/*.refused.tur; do
    name=$(basename "$f" .tur)
    want=$(sed -n '1s/^;; refused: //p' "$f")
    TUR_NO_GLOBAL_SPICES=1 "$TUR" --enable=owned-sig check "$f" >"$tmp/$name.out" 2>&1
    if [ -n "$want" ] && grep -F 'TUR-E0724' "$tmp/$name.out" | grep -qF "owner not placed: $want"; then
        ok=$((ok + 1))
    else
        bad=$((bad + 1))
        echo "BAD $name: wanted TUR-E0724 '$want', got: $(grep -m1 'error' "$tmp/$name.out" | cut -c1-200)"
    fi
done
for f in "$here"/explain/*.accepted.tur; do
    name=$(basename "$f" .tur)
    want=$(sed -n '1s/^;; prints: //p' "$f")
    got=clean
    if ! TUR_NO_GLOBAL_SPICES=1 TUR_RUNTIME=source \
         TUR_CC_FLAGS="-O1 -g -std=c99 -Wall -Wfloat-conversion -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src" \
         "$TUR" --enable=owned-sig build "$f" -o "$tmp/$name.bin" >"$tmp/$name.build" 2>&1; then
        got="does not build: $(grep -m1 'error' "$tmp/$name.build" | cut -c1-200)"
    elif ! ASAN_OPTIONS=detect_leaks=1:exitcode=23 LSAN_OPTIONS=use_stacks=0:use_registers=0 \
           "$tmp/$name.bin" >"$tmp/$name.stdout" 2>"$tmp/$name.err"; then
        if grep -q 'LeakSanitizer' "$tmp/$name.err"; then got=leak; else got=UNSOUND; fi
    elif [ "$(tr '\n' ' ' < "$tmp/$name.stdout" | sed 's/ $//')" != "$want" ]; then
        got="prints '$(tr '\n' ' ' < "$tmp/$name.stdout" | sed 's/ $//')', wanted '$want'"
    elif grep -q 'TUR-W07' "$tmp/$name.build"; then
        got="warns: $(grep -m1 -o 'TUR-W07[0-9]*' "$tmp/$name.build")"
    fi
    if [ "$got" = clean ]; then ok=$((ok + 1)); else bad=$((bad + 1)); echo "BAD $name: $got"; fi
done
echo "owned-explain: $ok as written, $bad not"
[ "$bad" -eq 0 ]
