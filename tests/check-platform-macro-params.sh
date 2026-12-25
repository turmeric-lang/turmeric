#!/usr/bin/env bash
# tests/check-platform-macro-params.sh -- pin
# `param-or-field-named-far-or-near-fails-on-windows` on every host.
#
# MinGW's headers define `far`, `near`, `pascal`, `cdecl`, `interface`,
# `small` and `hyper` as object-like macros, so a parameter, local, struct
# field or closure capture of one of those names did not compile on Windows.
# A unit now `#undef`s the ones it names, after its includes
# (platform_macro_undef_splice, src/compiler/emit_core.c).
#
# The fixtures themselves only prove that on a Windows runner.  This script
# proves it anywhere: it takes the C `tur` emits, DEFINES the seven macros
# just above the unit's `#undef` block (where the Windows headers would have
# left them), and compiles that.  A control compiles the same text with the
# `#undef` lines removed and requires it to FAIL, so a pass cannot come from
# a simulation that has stopped biting.
#
# Checked:
#   1. single file  -- tests/fixtures/platform-macro-params;
#   2. placement    -- no `#include` follows the block;
#   3. no churn     -- a unit that names none of them has no block;
#   4. separate compilation (`tur build --shared`) -- each module's .h and .c
#      of tests/fixtures/platform-macro-params-multi-module, where the header
#      carries the struct and an importer only reads its fields.
set -uo pipefail
cd "$(dirname "$0")/.."
REPO="$PWD"

TUR="${TUR:-$REPO/build/tur}"
CC_BIN="${CC:-cc}"
WORK="$(mktemp -d -t tur-pmp.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}"
export TUR_NO_GLOBAL_SPICES=1

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); echo "PASS $1"; }
fail() { FAIL=$((FAIL + 1)); echo "FAIL $1 -- $2"; }

if [ ! -x "$TUR" ]; then
    echo "tests: $TUR not built; run 'tur run build' first" >&2
    exit 2
fi

MARK='/* A macro in the Windows headers, a name in this unit. */'
NAMES='cdecl far hyper interface near pascal small'

# simulate IN OUT: the macros as the Windows headers leave them, written just
# above the unit's #undef block.  A file with no block is copied unchanged.
simulate() {
    awk -v mark="$MARK" '
        $0 == mark && !done {
            print "#define far"
            print "#define near"
            print "#define cdecl"
            print "#define pascal volatile"
            print "#define interface struct"
            print "#define small char"
            print "#define hyper long"
            done = 1
        }
        { print }' "$1" > "$2"
}

# strip_undefs IN OUT: the control -- the same text without the fix.
strip_undefs() {
    grep -vE '^#undef (cdecl|far|hyper|interface|near|pascal|small)$' "$1" > "$2"
}

syntax_ok() { "$CC_BIN" -w -fsyntax-only "$@" > "$WORK/cc.log" 2>&1; }

# --- 1) single file ---------------------------------------------------------
FX="$REPO/tests/fixtures/platform-macro-params/input.tur"
if ! "$TUR" emit-c "$FX" > "$WORK/unit.c" 2> "$WORK/emit.log"; then
    fail "pmp-emit" "tur emit-c failed: $(head -3 "$WORK/emit.log")"
else
    missing=""
    for n in $NAMES; do
        grep -qx "#undef $n" "$WORK/unit.c" || missing="$missing $n"
    done
    if grep -qxF "$MARK" "$WORK/unit.c" && [ -z "$missing" ]; then
        pass "pmp-undef-block"
    else
        fail "pmp-undef-block" "no #undef for:${missing:- (block missing)}"
    fi

    simulate "$WORK/unit.c" "$WORK/sim.c"
    if syntax_ok "$WORK/sim.c"; then
        pass "pmp-compiles-with-windows-macros"
    else
        fail "pmp-compiles-with-windows-macros" "$(head -5 "$WORK/cc.log")"
    fi

    strip_undefs "$WORK/sim.c" "$WORK/ctl.c"
    if syntax_ok "$WORK/ctl.c"; then
        fail "pmp-control-fails-without-undef" \
            "compiled without the #undef lines: the simulation proves nothing"
    else
        pass "pmp-control-fails-without-undef"
    fi

    # --- 2) placement: nothing is included below the block. -----------------
    after=$(awk -v mark="$MARK" '
        $0 == mark { seen = 1 }
        seen && /^[ \t]*#[ \t]*include/ { n++ }
        END { print n + 0 }' "$WORK/unit.c")
    if [ "$after" = "0" ]; then
        pass "pmp-block-after-includes"
    else
        fail "pmp-block-after-includes" "$after #include line(s) below the block"
    fi
fi

# --- 3) a unit that names none of them is untouched --------------------------
# platform-macro-names uses the seven as GLOBALS only, which are prefixed.
if "$TUR" emit-c "$REPO/tests/fixtures/platform-macro-names/input.tur" \
        > "$WORK/names.c" 2> "$WORK/emit.log"; then
    if grep -qxF "$MARK" "$WORK/names.c" ||
       grep -qE '^#undef (cdecl|far|hyper|interface|near|pascal|small)$' "$WORK/names.c"; then
        fail "pmp-no-block-when-unused" "a block was emitted for a unit of globals"
    else
        pass "pmp-no-block-when-unused"
    fi
else
    fail "pmp-no-block-when-unused" "tur emit-c failed: $(head -3 "$WORK/emit.log")"
fi

# --- 4) separate compilation -------------------------------------------------
cp -R "$REPO/tests/fixtures/platform-macro-params-multi-module" "$WORK/proj"
BD="$WORK/bd"
build_out=$(cd "$WORK" && "$TUR" build --shared "$WORK/proj" \
    --build-dir "$BD" -o "$WORK/libapp.so" 2>&1)
build_rc=$?
if [ $build_rc -ne 0 ]; then
    fail "pmp-modules-build" "tur build --shared exit=$build_rc: $build_out"
else
    pass "pmp-modules-build"
    mkdir -p "$WORK/sim" "$WORK/ctl"
    for f in "$BD/obj"/*.h "$BD/obj"/*.c; do
        [ -f "$f" ] || continue
        simulate "$f" "$WORK/sim/$(basename "$f")"
        strip_undefs "$WORK/sim/$(basename "$f")" "$WORK/ctl/$(basename "$f")"
    done
    for m in app__geom app__main; do
        if [ ! -f "$WORK/sim/$m.c" ]; then
            fail "pmp-module-$m" "no $m.c in $BD/obj"
            continue
        fi
        if syntax_ok -I "$WORK/sim" "$WORK/sim/$m.c"; then
            pass "pmp-module-$m-compiles-with-windows-macros"
        else
            fail "pmp-module-$m-compiles-with-windows-macros" \
                "$(head -5 "$WORK/cc.log")"
        fi
        if syntax_ok -I "$WORK/ctl" "$WORK/ctl/$m.c"; then
            fail "pmp-module-$m-control-fails-without-undef" \
                "compiled without the #undef lines"
        else
            pass "pmp-module-$m-control-fails-without-undef"
        fi
    done
    # The header is what an importer reads first: it must carry its own block.
    if grep -qx "#undef far" "$BD/obj/app__geom.h" &&
       grep -qx "#undef near" "$BD/obj/app__geom.h"; then
        pass "pmp-module-header-has-block"
    else
        fail "pmp-module-header-has-block" "app__geom.h has no #undef far / near"
    fi
fi

echo "summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
