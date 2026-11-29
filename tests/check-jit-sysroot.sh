#!/usr/bin/env bash
# tests/check-jit-sysroot.sh -- `tur jit` compiles from a sysroot pack, and
# reads no system header from disk when one is loaded.
#
# The engine is a C compiler, and without help it opens the host's libc
# headers at every compile -- which fails on any machine that has no C
# toolchain installed (docs/archive/jit-embedding-is-not-toolchain-free.md).
# A sysroot pack is those headers captured to one file.  This checks the
# command-line face of it:
#
#   capture      `tur jit --capture-sysroot <pack>` writes one
#   use          TUR_JIT_SYSROOT=<pack> runs a program, and the engine reports
#                zero headers opened from disk
#   exclusive    a header that is NOT in the pack is not found, even though
#                this machine has it: a loaded pack replaces the system
#                include directories, it does not sit in front of them
#   bad packs    a file that is not a pack, a pack for another target and a
#                truncated one are each ignored with a reason, and the program
#                still runs from the host's headers
#   no capture   under a loaded pack, capturing is refused
#
# The embedding API's side of the same thing is tests/turi/jit-embed.c.
#
# Usage: bash tests/check-jit-sysroot.sh [build-dir]   (default: build)
set -u
cd "$(dirname "$0")/.."
BUILD="${1:-build}"
TUR="$BUILD/tur"
[ -x "$TUR" ] || TUR="$BUILD/tur.exe"
if [ ! -x "$TUR" ]; then
    echo "check-jit-sysroot: no tur in $BUILD" >&2
    exit 2
fi
export TUR_NO_GLOBAL_SPICES=1
# The program runs inside tur, whose engine keeps process-lifetime state.
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
FAILED=0
pass() { echo "PASS check-jit-sysroot: $*"; }
fail() { echo "FAIL check-jit-sysroot: $*"; FAILED=1; }

cat > "$TMP/hello.tur" <<'TUR'
(defn main [] : int
  (println "sysroot ok")
  0)
TUR

if ! "$TUR" jit "$TMP/hello.tur" > "$TMP/plain.out" 2> "$TMP/plain.err"; then
    if grep -q 'no JIT engine\|without.*JIT\|TUR_JIT' "$TMP/plain.err"; then
        echo "SKIP check-jit-sysroot: $TUR has no JIT engine"
        exit 0
    fi
fi

PACK="$TMP/sys.pack"
if ! "$TUR" jit --capture-sysroot "$PACK" > "$TMP/capture.out" 2> "$TMP/capture.err"; then
    # No headers to capture (the machine a pack is for), or a platform the
    # engine does not read system headers on.  Nothing here can be checked.
    echo "SKIP check-jit-sysroot: no pack captured here: $(cat "$TMP/capture.err")"
    exit 0
fi
if grep -q 'system headers for' "$TMP/capture.out" && [ -s "$PACK" ]; then
    pass "capture ($(cat "$TMP/capture.out" | sed 's/^.*: //'))"
else
    fail "capture printed '$(cat "$TMP/capture.out")' and left $(wc -c < "$PACK") bytes"
fi

# use
out="$(TUR_JIT_TIMING=1 TUR_JIT_SYSROOT="$PACK" "$TUR" jit "$TMP/hello.tur" 2> "$TMP/use.err")"
if [ "$out" != "sysroot ok" ]; then
    fail "use: printed '$out'"
    sed 's/^/    | /' "$TMP/use.err" | grep -v 'warning --' | tail -15
elif grep -q 'falling back to the cc path' "$TMP/use.err"; then
    fail "use: the program ran, but through the cc fallback"
elif ! grep -q 'sysroot.*loaded' "$TMP/use.err"; then
    fail "use: the engine never reported loading the pack"
elif ! grep 'TUR_JIT_TIMING.headers' "$TMP/use.err" | grep -q ' 0 from disk (sysroot pack loaded)'; then
    fail "use: headers were opened from disk: $(grep 'TUR_JIT_TIMING.headers' "$TMP/use.err")"
else
    pass "use ($(grep 'TUR_JIT_TIMING.headers' "$TMP/use.err" | cut -f3))"
fi

# exclusive: needs a header this machine has under a system root and the pack
# does not hold.  The test cannot plant one there, so it looks for a real one
# outside the engine's standard list.
OUTSIDE=""
for h in mntent.h utmp.h shadow.h ar.h; do
    if [ -f "/usr/include/$h" ] && ! grep -aq "^file [0-9]* /usr/include/$h\$" "$PACK"; then
        OUTSIDE="$h"; break
    fi
done
if [ -z "$OUTSIDE" ]; then
    echo "SKIP check-jit-sysroot: exclusive (no system header outside the pack to try)"
else
    cat > "$TMP/outside.tur" <<TUR
(defn probe [] : int
  \`\`\`c
  /* __tur_include__: #include <$OUTSIDE> */
  return 7;
  \`\`\`)
(defn main [] : int
  (println (probe))
  0)
TUR
    TUR_JIT_SYSROOT="$PACK" "$TUR" jit "$TMP/outside.tur" > "$TMP/outside.out" 2> "$TMP/outside.err"
    if grep -q "error in opening file $OUTSIDE" "$TMP/outside.err"; then
        pass "exclusive (<$OUTSIDE> is on this machine and was not found)"
    else
        fail "exclusive: <$OUTSIDE> is not in the pack, but the engine did not refuse it"
        grep -v 'warning --' "$TMP/outside.err" | sed 's/^/    | /' | tail -8
    fi
fi

# bad packs
printf 'not a pack\n' > "$TMP/garbage.pack"
sed 's/^target .*/target plan9-pdp11-libc/' "$PACK" > "$TMP/other.pack"
head -c "$(( $(wc -c < "$PACK") / 2 ))" "$PACK" > "$TMP/truncated.pack"
for kind in garbage other truncated; do
    out="$(TUR_JIT_SYSROOT="$TMP/$kind.pack" "$TUR" jit "$TMP/hello.tur" 2> "$TMP/bad.err")"
    if [ "$out" = "sysroot ok" ] && grep -q 'TUR_JIT_SYSROOT ignored' "$TMP/bad.err"; then
        pass "bad pack: $kind ($(grep 'TUR_JIT_SYSROOT ignored' "$TMP/bad.err" | sed 's/^.*ignored: //; s|/[^ ]*/||'))"
    else
        fail "bad pack: $kind -- printed '$out'"
        grep -v 'warning --' "$TMP/bad.err" | sed 's/^/    | /' | tail -5
    fi
done

# no capture under a pack
if TUR_JIT_SYSROOT="$PACK" "$TUR" jit --capture-sysroot "$TMP/again.pack" > /dev/null 2> "$TMP/again.err"; then
    fail "no capture: capturing succeeded with a pack loaded"
elif [ -e "$TMP/again.pack" ]; then
    fail "no capture: refused, but left a file behind"
else
    pass "no capture ($(sed 's/^.*pack: //' "$TMP/again.err"))"
fi

[ "$FAILED" -eq 0 ] && echo "check-jit-sysroot: all checks passed"
exit "$FAILED"
