# A `(Vec T)` ascribed to `ptr<void>` and passed to an inline-C `ptr<void>` parameter is emitted as an `int64_t` argument

**Severity:** low-medium (compile failure on clang, which makes
`-Wint-conversion` an error; gcc 13 only warns). A word-sized handle reaches
the callee intact, so the program is right wherever it compiles.

Filed 2026-11-29: turmeric#1505's `tur_embed_attach_spice` fixture wrote this
shape, passed on Linux, and failed to build its spice image on the macOS CI
leg. The fixture now gives its inline-C helpers typed `(Vec float)`
parameters instead.

## Repro

```turmeric
(defmodule ic/core
  (export hold)
  (defn __raw [xs : ptr<void>] : ptr<void>
    ```c
    int64_t *c = (int64_t *)malloc(sizeof(int64_t));
    for (int i = 0; i < 1; i++) c[i] = (int64_t)(intptr_t)xs;
    return (void *)c;
    ```)
  (defn hold [xs : (Vec float)] : ptr<void> (__raw (:: xs ptr<void>))))
```

`tur build --shared .` emits

```c
ic__core____raw((int64_t)(intptr_t)((void *)(intptr_t)(xs)))
```

for `static void *ic__core____raw(void *xs)`: gcc 13 warns "makes pointer
from integer without a cast", clang (and gcc with
`-Werror=int-conversion`) refuses.

## Root cause

Not traced. The inner `(void *)(intptr_t)` is the ascription; the outer
`(int64_t)(intptr_t)` looks like the carrier erasure the elaborator gives a
`:heap` node handed to an inline-C callee (CLAUDE.md "Region Store Hooks":
"the implicit typed-node -> `:int` argument of an inline-C callee"), applied
although the argument was already ascribed and the parameter is a pointer.
An opaque handle ascribed to `ptr<void>` in the same position
(`(__box-free-raw (:: b ptr<void>))`) compiles clean.

## Fix directions

1. Where the erasure is emitted, spell the argument in the parameter's C
   type when that is a pointer (`(void *)(intptr_t)`), as the carrier
   bridges elsewhere do.
2. Or skip the erasure for an argument that is itself an erasing ascription
   to a pointer type -- its region note is already taken at the ascription.
