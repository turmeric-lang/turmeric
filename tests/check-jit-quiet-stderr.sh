#!/usr/bin/env bash
# tests/check-jit-quiet-stderr.sh --
# docs/archive/jit-c2mir-warnings-on-every-program.md: `tur jit` printed six
# c2mir warnings on every program, hello world included -- "unknown pragma"
# for the preamble's three `#pragma GCC diagnostic` lines and "empty
# struct/union" for each nullary constructor's `struct { } None;` payload.
# A user then cannot tell the program's own warnings from the engine's.
#
#   1. hello world, and a program of nullary constructors, leave stderr empty
#      (Linux: another host's system headers may have warnings of their own);
#   2. an empty struct in the user's inline C is still reported -- the filter
#      drops only the emitter's own payload line;
#   3. TUR_JIT_DUMP_C is the text c2mir read: that warning's <tur-jit>:LINE
#      names the inline-C line in the dump.
set -uo pipefail
cd "$(dirname "$0")/.."
TUR_REL="${TUR:-./build/tur}"
TUR="$(cd "$(dirname "$TUR_REL")" && pwd)/$(basename "$TUR_REL")"
NAME=check-jit-quiet-stderr
if [ ! -x "$TUR" ]; then
    echo "$NAME: $TUR not built" >&2
    exit 2
fi
case "$(uname -s)" in
    Linux|Darwin) ;;
    *) echo "SKIP $NAME: Linux and macOS only"; exit 0 ;;
esac
probe=$("$TUR" jit /nonexistent-tur-jit-probe.tur 2>&1 || true)
case "$probe" in
    *"carries no JIT"*) echo "SKIP $NAME: $TUR carries no JIT engine"; exit 0 ;;
esac
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_leaks=0"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fail=0

cat > "$TMP/hello.tur" <<'EOF'
(defn main [] : int (do (println "hi") 0))
EOF
cat > "$TMP/colors.tur" <<'EOF'
(defdata Color (Red) (Green) (Blue))
(defn code [c : Color] : int (match c (Red) 1 (Green) 2 (Blue) 3))
(defn main [] : int (do (println (+ (code (Green)) (code (Blue)))) 0))
EOF
cat > "$TMP/user-empty.tur" <<'EOF'
(defn f [] : int
  ```c
  struct UserEmpty { } e; (void)e;
  return 3;
  ```)
(defn main [] : int (do (println (f)) 0))
EOF

run() {   # file, want-stdout
    "$TUR" jit "$TMP/$1" > "$TMP/out" 2> "$TMP/err"
    local rc=$?
    if [ "$rc" -ne 0 ] || [ "$(cat "$TMP/out")" != "$2" ]; then
        echo "FAIL $NAME ($1): exit $rc, stdout '$(cat "$TMP/out")', want '$2'"
        sed 's/^/    | /' "$TMP/err" | head -5
        fail=1
        return 1
    fi
}

if [ "$(uname -s)" = Linux ]; then
    for f in hello.tur:hi colors.tur:5; do
        run "${f%%:*}" "${f#*:}" || continue
        if [ -s "$TMP/err" ]; then
            echo "FAIL $NAME (${f%%:*}): stderr is not empty:"
            sed 's/^/    | /' "$TMP/err" | head -8
            fail=1
        fi
    done
fi

if TUR_JIT_DUMP_C="$TMP/dump.c" run user-empty.tur 3; then
    line=$(grep -o '^<tur-jit>:[0-9]*:[0-9]*: warning -- empty struct/union' "$TMP/err" \
           | head -1 | cut -d: -f2)
    if [ -z "$line" ]; then
        echo "FAIL $NAME (user-empty.tur): the inline C's empty struct is not reported:"
        sed 's/^/    | /' "$TMP/err" | head -5
        fail=1
    else
        named=$(sed -n "${line}p" "$TMP/dump.c")
        case "$named" in
            *'struct UserEmpty { }'*) ;;
            *) echo "FAIL $NAME (user-empty.tur): TUR_JIT_DUMP_C line $line is not the one c2mir named:"
               echo "    | $named"
               fail=1 ;;
        esac
    fi
fi

[ "$fail" -eq 0 ] && echo "PASS $NAME"
exit "$fail"
