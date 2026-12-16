#!/usr/bin/env bash
# build-manifold.sh -- Manifold's web archives, as the arcade module links
# them (the manifold spice; turmeric-arcade's solid-modeling examples).
#
#   build-manifold.sh MANIFOLD_SRC OUT_DIR
#     -> OUT_DIR/libmanifoldc.a     the C API: linked, and given import-table
#                                   rows, so a program's inline C can call it
#        OUT_DIR/libmanifold.a      Manifold itself  } linked only: C++
#        OUT_DIR/libClipper2.a      its 2D library   } internals
#        OUT_DIR/include/manifold/  manifoldc.h and types.h, for /sysinclude
#
# MANIFOLD_SRC is a Manifold checkout (the manifold spice pins v3.5.5).  The
# options are the spice's :cmake-deps options but one: MANIFOLD_PAR is OFF,
# because oneTBB does not build for the web, so manifold runs everything on
# the calling thread there.  The C and C++ flags are the module's (pthread,
# wasm exceptions; see build-raylib.sh).  Clipper2 is fetched by Manifold's
# own CMake at the commit it pins.  Needs the emsdk environment, cmake, git
# and network access the first time.  A rerun rebuilds nothing.
set -euo pipefail
SRC=$1
OUT=$2
[ -f "$SRC/bindings/c/include/manifold/manifoldc.h" ] || { echo "build-manifold.sh: no Manifold checkout at $SRC" >&2; exit 2; }
command -v emcmake >/dev/null || { echo "build-manifold.sh: emcmake is not on PATH (source the emsdk environment)" >&2; exit 2; }
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
SRC=$(cd "$SRC" && pwd)
if [ -f "$OUT/build/CMakeCache.txt" ] &&
   ! grep -qxF "CMAKE_HOME_DIRECTORY:INTERNAL=$SRC" "$OUT/build/CMakeCache.txt"; then
  rm -rf "$OUT/build"
fi
emcmake cmake -S "$SRC" -B "$OUT/build" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DMANIFOLD_TEST=OFF \
  -DMANIFOLD_PAR=OFF -DMANIFOLD_CROSS_SECTION=ON -DMANIFOLD_USE_BUILTIN_CLIPPER2=ON \
  -DMANIFOLD_PYBIND=OFF -DMANIFOLD_JSBIND=OFF \
  -DCMAKE_C_FLAGS="-pthread -fwasm-exceptions" \
  -DCMAKE_CXX_FLAGS="-pthread -fwasm-exceptions" > "$OUT/configure.log"
cmake --build "$OUT/build" -j"$(nproc 2>/dev/null || echo 4)" --target manifoldc > "$OUT/build.log"
for lib in manifoldc manifold Clipper2; do
  a=$(find "$OUT/build" -name "lib$lib.a" | head -1)
  [ -n "$a" ] || { echo "build-manifold.sh: no lib$lib.a under $OUT/build" >&2; exit 1; }
  cp "$a" "$OUT/lib$lib.a"
done
# The headers, each inside an #ifndef guard.  types.h guards itself with
# #pragma once and manifoldc.h not at all, and c2mir honours #pragma once
# only on Windows (docs/reported/c2mir-ignores-pragma-once.md); a program's
# inline C includes manifoldc.h once a block, so its typedefs would repeat.
rm -rf "$OUT/include"
mkdir -p "$OUT/include/manifold"
for h in manifoldc types; do
  g=TUR_ARCADE_MANIFOLD_${h}_H
  { echo "#ifndef $g"; echo "#define $g"
    grep -v '^#pragma once' "$SRC/bindings/c/include/manifold/$h.h"
    echo "#endif"; } > "$OUT/include/manifold/$h.h"
done
echo "build-manifold.sh: $OUT/libmanifoldc.a (Manifold $(git -C "$SRC" describe --tags --always 2>/dev/null || echo '?'))"
