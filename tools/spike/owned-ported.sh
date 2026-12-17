#!/usr/bin/env bash
# tools/spike/owned-ported.sh -- build the ported programs under
# --enable=owned-sig and check them.
#
# Each file in tools/spike/ported/ is a tests/fixtures/owned-* program that
# --enable=owned-sig refuses as written, with the smallest edit that makes it
# say who owns what (see docs/upcoming/owned-signatures-spike-plan.md).  It is
# built under AddressSanitizer, run with LeakSanitizer on, and its output is
# compared with the ORIGINAL fixture's expected.stdout.
#
# Prints, per program: the edit (a diff against the fixture), then
# CLEAN / LEAK / REFUSED / UNSOUND.  Exit status is always 0.
set -uo pipefail
cd "$(dirname "$0")/../.."
TUR="${TUR:-./build/tur}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
export TUR_NO_GLOBAL_SPICES=1 TUR_RUNTIME="${TUR_RUNTIME:-source}"
CCF="-O1 -g -std=c99 -Wall -fno-strict-aliasing -fsanitize=address -L$(dirname "$TUR")/src"
for src in tools/spike/ported/*.tur; do
    name="$(basename "$src" .tur)"
    fix="tests/fixtures/$name"
    echo "== $name"
    diff "$fix/input.tur" "$src" | grep '^[<>]' | sed 's/^/   /'
    if ! TUR_CC_FLAGS="$CCF" "$TUR" --enable=owned-sig build "$src" -o "$WORK/$name.bin" \
            > "$WORK/$name.build" 2>&1; then
        echo "   REFUSED"; grep -m3 'error' "$WORK/$name.build" | sed 's/^/   /'; continue
    fi
    if ! ASAN_OPTIONS="detect_leaks=0:exitcode=23" timeout 60 "$WORK/$name.bin" 2>"$WORK/$name.err" \
            | cmp -s - "$fix/expected.stdout"; then
        echo "   UNSOUND (wrong output or a sanitizer error)"; continue
    fi
    ASAN_OPTIONS="detect_leaks=1:exitcode=23" LSAN_OPTIONS="use_stacks=0:use_registers=0" \
        timeout 60 "$WORK/$name.bin" > /dev/null 2> "$WORK/$name.err"
    if [ $? -eq 23 ]; then
        echo "   LEAK  $(grep -m1 'SUMMARY' "$WORK/$name.err" | sed 's/.*: //')"
    else
        echo "   CLEAN"
    fi
done
