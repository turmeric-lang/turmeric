#!/usr/bin/env bash
# owned-probes.sh -- small programs written to attack the owned-sig rules.
#
# Each tools/spike/probes/*.tur starts with `;; expect: clean` (it must build,
# run with no sanitizer error and free everything) or `;; expect: refused`
# (the compiler must reject it with TUR-E0724).  A probe that does anything
# else is a hole in the rules, or a rule that got coarser.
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
for f in "$here"/probes/*.tur; do
    name=$(basename "$f" .tur)
    want=$(sed -n '1s/^;; expect: //p' "$f")
    got=clean
    if ! TUR_NO_GLOBAL_SPICES=1 TUR_RUNTIME=source \
         TUR_CC_FLAGS="-O1 -g -std=c99 -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src" \
         "$TUR" "${flags[@]}" build "$f" -o "$tmp/$name.bin" >"$tmp/$name.build" 2>&1; then
        if grep -q 'TUR-E0724' "$tmp/$name.build"; then got=refused; else got=build-error; fi
    elif ! ASAN_OPTIONS=detect_leaks=1:exitcode=23 LSAN_OPTIONS=use_stacks=0:use_registers=0 \
           "$tmp/$name.bin" >"$tmp/$name.out" 2>&1; then
        if grep -q 'LeakSanitizer' "$tmp/$name.out"; then got=leak; else got=UNSOUND; fi
    fi
    if [ "$got" = "$want" ]; then ok=$((ok + 1)); else bad=$((bad + 1)); echo "PROBE FAIL $name: expected $want, got $got"; fi
done
echo "owned-probes: $ok as expected, $bad not"
[ "$bad" -eq 0 ]
