# c2mir honours `#pragma once` only on Windows

**Severity:** low (a header guarded only by `#pragma once` is read again on
every `#include`; a second definition of a type in it is then an error).

Found 2026-12-15 adding Manifold to the arcade module
(`tools/wasm-jit/arcade/build-manifold.sh`). Manifold's
`bindings/c/include/manifold/types.h` guards itself with `#pragma once`, and
the manifold spice's inline C includes `<manifold/manifoldc.h>` (which
includes `types.h`) once in every block. cc reads it once; the page's c2mir
read it every time and stopped:

```
/sysinclude/manifold/types.h:37:16: tag ManifoldManifoldPair redeclaration
/sysinclude/manifold/types.h:40:3: repeated declaration ManifoldManifoldPair
...
tur: the page's compiler cannot run this program (c2mir rejected the generated C (see above))
```

## Repro

Two headers that include one `#pragma once` header, each included from its
own inline-C block. (The same header included from two blocks is not
enough: the JIT hoists a block's includes and drops repeated lines.)

```c
/* once.h */
#pragma once
typedef struct { long x; } P;
/* a.h */
#include "once.h"
static long fa(void) { P p = {1}; return p.x; }
/* b.h */
#include "once.h"
static long fb(void) { P p = {2}; return p.x; }
```

````turmeric
(defn a [] : int
  ```c
  #include "/abs/path/a.h"
  return fa();
  ```)
(defn b [] : int
  ```c
  #include "/abs/path/b.h"
  return fb();
  ```)
(defn main [] : int
  (println (+ (a) (b)))
  0)
````

`tur run` prints `3`. `tur jit`, on macOS at `main` `0b5b7e3`:

```
once.h:1:2: warning -- unknown pragma
once.h:2:28: repeated declaration P
tur: warning: TUR-W0070: jit engine could not compile this program (see diagnostics above); falling back to the cc path
```

Natively the cc fallback hides it; the wasm JIT module has no cc to fall
back to, so in the arcade the program is refused.

## Root cause

`check_pragma` (`external/mir/c2mir/c2mir.c`) records the file in
`once_include_files` only inside `#ifdef _WIN32`. On every other host the
pragma falls through to "unknown pragma" and is ignored.

## Fix directions

1. Drop the `#ifdef _WIN32` around the `once` branch, so every host records
   the file (a MIR change; see `external/mir/VENDORED.md` and the MIR-fork
   rule in CLAUDE.md -- batch it with the next fork PR).
2. Until then, wrap such a header in an `#ifndef` guard where it is embedded:
   `build-manifold.sh` does that for Manifold's two headers.
