#!/usr/bin/env bash
# build.sh -- the arcade module (raylib-web-playground-plan P1 / J0): the
# JSPI build of the browser JIT module with raylib's web archive and raylib.h
# linked and embedded, plus every packaged spice's own C -- its :build-opts
# :c-sources compiled and linked (raylib's rl_web_loop.c, raygui's
# raygui_impl.c), the headers of its :c-includes embedded (raygui.h) -- and
# beside it the spice packages (J2): OUT_DIR/wasm-jit/spices/, one
# <name>.json per spice and an index.json (pack-spices.py), which the page
# mounts after the module has started (spices.js) -- the spices' Turmeric
# sources are data, so adding one is a repack, not a relink.
# Run by the tur_wasm_arcade CMake target; it can be run by hand.
#
#   RAYLIB_SRC=<raylib 5.5 checkout> TUR_SPICES=<turmeric-spices checkout> \
#   bash tools/wasm-jit/arcade/build.sh OUT_DIR
#
#   RAYLIB_LIB=<web libraylib.a>   use this archive instead of building one
#                                  into OUT_DIR/raylib (build-raylib.sh)
#   MANIFOLD_SRC=<Manifold v3.5.5 checkout>
#                                  also link Manifold (build-manifold.sh, into
#                                  OUT_DIR/manifold): its C API gets import-
#                                  table rows and its headers /sysinclude, so
#                                  the manifold spice's inline C runs, and the
#                                  default list gains manifold and
#                                  manifold-raylib
#   MANIFOLD_DIR=<dir>             use build-manifold.sh output already there
#                                  instead of building from MANIFOLD_SRC
#   TUR_ARCADE_SPICE_LIST="a b"    the spices to package (default: raylib
#                                  math raygui ecs ecs-raylib, and manifold
#                                  manifold-raylib with Manifold); the list
#                                  must be closed under each spice's :spices
#                                  deps
#   TUR_WASM_BUILD_DIR=<dir>       the configured -DTUR_WASM=ON build whose
#                                  wasm-jit/sources.txt and stdlib-pkg/ the
#                                  module is made from (default build-wasm/)
#
# The result is OUT_DIR/wasm-jit/turmeric-jit.{js,wasm}, stdlib.data, spices/,
# spices.js (the loader), lsp-worker.js (the language server's worker) and
# doc-names.json (the stdlib's and these spices' one-line docs, for hover),
# copied so a page takes them with the module; the tur_wasm_arcade target adds
# the stock turmeric.{js,wasm} that worker runs.  It
# is the JSPI module (TUR_WASM_JIT_JSPI=1), never built over
# build-wasm/wasm-jit, whose module web/public serves to Try Turmeric's
# Compile engine: under JSPI turi_wasm_jit_run returns a Promise, which that
# page does not await, and a browser without JSPI cannot load it at all.
# OUT_DIR is a full object build the first time and a relink after.
set -euo pipefail
OUT=$1
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
BUILD=${TUR_WASM_BUILD_DIR:-$ROOT/build-wasm}
: "${RAYLIB_SRC:?RAYLIB_SRC: a raylib 5.5 checkout}"
: "${TUR_SPICES:?TUR_SPICES: a turmeric-spices checkout}"
[ -f "$BUILD/wasm-jit/sources.txt" ] || { echo "build.sh: no $BUILD/wasm-jit/sources.txt (configure it with -DTUR_WASM=ON)" >&2; exit 2; }
[ -f "$TUR_SPICES/spices/raylib/c/raylib/rl_web_loop.c" ] || { echo "build.sh: no raylib spice under $TUR_SPICES" >&2; exit 2; }
command -v emcc >/dev/null || { echo "build.sh: emcc is not on PATH" >&2; exit 2; }
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

if [ -z "${RAYLIB_LIB:-}" ]; then
  bash "$HERE/build-raylib.sh" "$RAYLIB_SRC" "$OUT/raylib"
  RAYLIB_LIB=$OUT/raylib/libraylib.a
fi
[ -f "$RAYLIB_LIB" ] || { echo "build.sh: no $RAYLIB_LIB" >&2; exit 2; }

# Manifold (optional): its C API is called by the manifold spice's inline C
# and c/manifold/turmanifold.c, so it is linked with import-table rows; its
# C++ internals only by the link.
MANIFOLD_INC=""
MANIFOLD_OBJS=""
MANIFOLD_LINK=""
MANIFOLD_HDRS=""
if [ -n "${MANIFOLD_SRC:-}" ] && [ -z "${MANIFOLD_DIR:-}" ]; then
  bash "$HERE/build-manifold.sh" "$MANIFOLD_SRC" "$OUT/manifold"
  MANIFOLD_DIR=$OUT/manifold
fi
DEFAULT_SPICES="raylib math raygui ecs ecs-raylib"
if [ -n "${MANIFOLD_DIR:-}" ]; then
  [ -f "$MANIFOLD_DIR/libmanifoldc.a" ] || { echo "build.sh: no $MANIFOLD_DIR/libmanifoldc.a" >&2; exit 2; }
  MANIFOLD_INC=$MANIFOLD_DIR/include
  MANIFOLD_OBJS=" $MANIFOLD_DIR/libmanifoldc.a"
  MANIFOLD_LINK="$MANIFOLD_DIR/libmanifold.a $MANIFOLD_DIR/libClipper2.a"
  for h in manifoldc.h types.h; do
    MANIFOLD_HDRS="$MANIFOLD_HDRS $MANIFOLD_INC/manifold/$h@manifold/$h"
  done
  DEFAULT_SPICES="$DEFAULT_SPICES manifold manifold-raylib"
fi

SPICE_LIST=${TUR_ARCADE_SPICE_LIST:-$DEFAULT_SPICES}

# The spices' own C (pack-spices.py --native): each :c-sources file compiled
# the way the module's own objects are (pthread, wasm EH, -O2), against
# raylib's headers and the spice's :c-includes, and each header of those
# dirs embedded beside raylib.h for the program's inline C.  A spice's C is
# linked, not packaged: the page can add Turmeric after start-up, not code
# for the import table.
NATIVE_OBJS=""
NATIVE_HDRS=""
rm -rf "$OUT/native"
# shellcheck disable=SC2086
NATIVE=$(python3 "$HERE/pack-spices.py" --native "$TUR_SPICES" $SPICE_LIST)
while read -r kind name path incs; do
  case "$kind" in
    src)
      obj="$OUT/native/$name/$(basename "${path%.c}").o"
      mkdir -p "$(dirname "$obj")"
      inc_flags=()
      for i in $incs; do inc_flags+=("-I$i"); done
      [ -z "$MANIFOLD_INC" ] || inc_flags+=("-I$MANIFOLD_INC")
      emcc -c "$path" -o "$obj" -I"$RAYLIB_SRC/src" "${inc_flags[@]}" \
        -pthread -fwasm-exceptions -O2
      NATIVE_OBJS="$NATIVE_OBJS $obj" ;;
    hdr) NATIVE_HDRS="$NATIVE_HDRS $path@$incs" ;;
    "") ;;
    *) echo "build.sh: pack-spices.py --native: unexpected line '$kind'" >&2; exit 1 ;;
  esac
done <<< "$NATIVE"

export TUR_WASM_JIT_JSPI=1
export TUR_WASM_JIT_EXTRA_OBJECTS="$RAYLIB_LIB$NATIVE_OBJS$MANIFOLD_OBJS"
export TUR_WASM_JIT_LINK_OBJECTS="$MANIFOLD_LINK"
export TUR_WASM_JIT_EXTRA_HEADERS="$RAYLIB_SRC/src/raylib.h$NATIVE_HDRS$MANIFOLD_HDRS"
# The GL flags pkg_web_compose_link_flags (src/compiler/pkg.c) gives a
# :web :canvas :gl :es3 project.
export TUR_WASM_JIT_EXTRA_LINK="-sUSE_GLFW=3 -sGL_ENABLE_GET_PROC_ADDRESS -sMAX_WEBGL_VERSION=2"
# Manifold is C++: link libc++ and libc++abi, as em++ would.
[ -z "${MANIFOLD_DIR:-}" ] || TUR_WASM_JIT_EXTRA_LINK="$TUR_WASM_JIT_EXTRA_LINK -sDEFAULT_TO_CXX"
bash "$ROOT/tools/wasm-jit/build-module.sh" "$OUT/wasm-jit" "$BUILD/wasm-jit/sources.txt" \
  "$(tr -d '\n' < "$ROOT/VERSION")" "${TUR_MIR_SOURCE_DIR:-$ROOT/external/mir}" "$BUILD/stdlib-pkg"
# shellcheck disable=SC2086
rm -rf "$OUT/wasm-jit/spices"
python3 "$HERE/pack-spices.py" "$TUR_SPICES" "$OUT/wasm-jit/spices" $SPICE_LIST
# The doc table the editor's hover falls back to (doc-names.py): the stdlib
# and these spices, one summary line a name.
# shellcheck disable=SC2086
python3 "$HERE/doc-names.py" "$TUR_SPICES" "$OUT/wasm-jit/doc-names.json" $SPICE_LIST
cp "$HERE/spices.js" "$OUT/wasm-jit/spices.js"
cp "$HERE/lsp-worker.js" "$OUT/wasm-jit/lsp-worker.js"
grep -q promising "$OUT/wasm-jit/turmeric-jit.js" || { echo "build.sh: the module is not a JSPI build (no promising export)" >&2; exit 1; }
echo "build.sh: arcade module at $OUT/wasm-jit (raylib $(git -C "$RAYLIB_SRC" describe --tags --always 2>/dev/null || echo '?'))"
