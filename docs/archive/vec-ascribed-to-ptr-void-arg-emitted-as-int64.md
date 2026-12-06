# A `(Vec T)` ascribed to `ptr<void>` and passed to an inline-C `ptr<void>` parameter is emitted as an `int64_t` argument

**Status: RESOLVED 2026-12-05.** The repro now emits
`__raw((void *)(intptr_t)(xs))` and builds under clang and gcc, and the
report's `tur build --shared .` spice builds with `CC=clang`. Fix direction 2,
applied at the bridge that added the cast rather than at the erasure.

The bug was wider than filed. It also hit a Turmeric-bodied `ptr<void>`
consumer, a `(MutableMap int int)`, a generic `(Vec A)` and a call from `main`.
Only an opaque `^heap` struct escaped it, as the report said. Pinned by
`tests/fixtures/heap-ascribed-to-ptr-void-arg`, which covers all six shapes.
Without the fix the suite fails it on the cc-warning ratchet
(`-Wint-conversion` on `__tag` and `tag2`). The program's output was right
either way.

**Root cause, traced:** it was not the elaborator's erasure.
`emit_expr.c`'s call-argument emitter strips an argument's ascriptions, so
the argument reaches the bridges as the bare `(Vec float)` local. The
pointer-formal rule (`pk == TY_PTR_VOID`, `cast_to_void_ptr`) spelled it
correctly, as `(void *)(intptr_t)(xs)`. Then the end-to-end-monomorphization
"bucket A" bridge (trace site `spec-call-arg`) saw a `:heap` argument with
by-value carrier ABI and wrapped it in `emit_carrier_reinterpret`. That bridge
is for a callee slot that *is* the int64 carrier. It had exemptions for a
typed-heap-pointer formal and for a spec that types the slot as the heap
pointer, but none for a plain pointer formal. It now also skips when the
callee's declared parameter is `ptr<void>`/`rc`/`ref`/`weak`, or its recorded
C parameter type is `void *`. A typed pointer that no earlier rule bridged
converts to `void *` implicitly, so nothing more is needed.

An opaque `^heap` struct missed the bug because `expr_emits_byvalue_carrier_abi`
is false for it.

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
