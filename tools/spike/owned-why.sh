#!/usr/bin/env bash
# owned-why.sh -- why each global owned-sig keeps (TUR-W0721/W0725) is kept.
#
# For every fixture/probe given (default: the owned-* fixtures and the spike
# probes), compiles with --enable=owned-sig and TUR_OSIG_WHY=1 and prints one
# line per kept global: the facts that decide whether counting the calls in
# progress through it would let it be freed (gset: a lambda, or what one calls
# by name, may assign it), and the source line of the branch that kept it.
# Read-only: emit-c only, nothing is run.
set -u
TUR=${TUR:-./build/tur}
SRC=src/compiler/elab_ownsig.c
if [ $# -eq 0 ]; then
  set -- tests/fixtures/owned-*/ tests/fixtures/thread-local-*/ tools/spike/probes/*.tur
fi
for a in "$@"; do
  if [ -d "$a" ]; then f=$(ls "$a"/*.tur 2>/dev/null | head -1); n=$(basename "$a")
  else f=$a; n=$(basename "$a" .tur); fi
  [ -n "$f" ] || continue
  TUR_OSIG_WHY=1 "$TUR" --enable=owned-sig emit-c "$f" 2>&1 >/dev/null | grep '^OSIG-WHY' | sort -u |
  while read -r _ g rest; do
    line=$(sed -E 's/.*line=([0-9]+).*/\1/' <<<"$rest")
    src=$(sed -n "$((line-1)),${line}p" "$SRC" | sed -E 's/^ +//' | tr '\n' ' ')
    echo "$n: $g $rest | $src"
  done
done
