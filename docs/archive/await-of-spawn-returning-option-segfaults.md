# Awaiting a spawn whose body returns an `(Option int)` segfaults

**Severity: high (SIGSEGV, no diagnostic; on `main` at `a3102ddf`).** Filed
2026-11-30; found measuring
[closure-result-view-walk-gives-up-early](../reported/closure-result-view-walk-gives-up-early.md).
**Fixed 2026-12-06** (see [Fix](#fix) at the end).

## Repro

```turmeric
(defn wrap [n : int] : (Option int) (Some n))
(defn spawn-opt [k : int] : int
  (match (await (async (fn [] : (Option int) (wrap k))))
    (Some v) v
    (None)   0))
(defn main [] : nil
  (println (spawn-opt 5)))   ; 5 -- SIGSEGV instead
```

## Root cause (from the emitted C)

The lambda's thunk returns the by-value monomorph, a two-word struct:

```c
static tur_adt_Option__int __fn_8(void * __env_p_11) { ... }
```

The spawn stores it in the env as a word (`__t205->__fn = (int64_t)(intptr_t)__fn_8`)
and `tur_async_fiber_closure` calls it as `int64_t (*)(void *)`, so the
future's value is the first word of the struct -- the tag. The awaiting
continuation then reads that word as a pointer to the carrier layout:

```c
tur_adt_Option *__t208 = (tur_adt_Option *)(intptr_t)(__t0);
if (__t208->tag == 1) { ... }      /* dereferences the tag */
```

Two representations of one value with nothing between them: the spawn has a
typed path (`__async_wrap_N`, a file-scope wrapper at the thunk's real
prototype that converts the result to its slot bits; `EX_ASYNC`,
`src/compiler/emit_expr.c`), but it is not taken for a by-value aggregate
result.

## Fix direction

Route an aggregate-result thunk through the typed wrapper and box the result
into the carrier the await side reads (as every aggregate entering a one-word
slot is, `emit_agg_box`), with the await owning that box; or have the await
side read the by-value struct out of a box the wrapper made. Either way the
spawn and the await must agree on one word. A float payload already goes
through the wrapper (`await-fresh-spawn-future-freed`).

## Fix

The spawn and the await now agree on one word: a box.

- **Spawn** (`EX_ASYNC`, `src/compiler/emit_expr.c`). A by-value aggregate
  result -- a by-value ADT monomorph or a plain (non-`:heap`) struct,
  `async_payload_is_boxed` -- takes the typed wrapper `__async_wrap_N`. It
  calls the thunk at its real prototype, copies the value into a malloc'd
  box, notes the box's words for regions and returns the box as the slot
  word. The payload of an `(Option int)` is a `TY_APP`, which
  `emit_resolve_type` leaves as it is, so the test asks
  `emit_type_is_byvalue_adt` rather than the resolved kind.
- **Type** (`elab_await`, `src/compiler/elab_concurrent.c`). The await is
  typed at the thunk's result for a struct, an ADT and a concrete ADT
  application too, not only for a word-shaped scalar. Typed `int`, the
  `Err` binder of a `(Result int cstr)` printed as a number, and a struct's
  fields could not be read at all ("no typeclass method found for 'y'").
- **Read, direct path** (`EX_AWAIT`). The await copies the value out of the
  box. An await that owns its future -- a spawn written at the await -- is
  the box's only reader and frees it. An await of a held future leaves the
  box: the program may await it again.
- **Read, CPS path.** The continuation's Tier C slot load already reads a
  box of exactly this shape (`slot_load`, `src/compiler/emit_cps_ir.c`).
  When the await owns its future, the lifted continuation hands the box to
  the reap list once (`__dk_reap_ptr_once`, flag `g_lh_await_box_reap`).

A carrier or `:heap` result is the pointer word it already was, now read
back with a cast to its C type.

The held future itself is still never freed (64 B per future, with or
without an aggregate payload); that predates this fix.

Fixture: `async-await-aggregate-payload` (leak-checked) covers `(Option
int)` matched inline and let-bound, `(Result int cstr)` on both arms, a
struct read field by field, two awaits in a row, a branching continuation,
a named thunk, a nested `(Option (Option int))` and an expression body (a
`handle`). The interpreter prints the same. A held future awaited twice reads
the right value both times (probed by hand; it is not in the leak-checked
fixture because the future itself leaks).
