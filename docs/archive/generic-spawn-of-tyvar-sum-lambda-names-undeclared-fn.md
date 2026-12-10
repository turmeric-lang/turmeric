# A generic function spawning a lambda whose result is `(Option A)` does not compile

**Severity: low-medium (a C build failure, no `.tur` diagnostic).** Filed
2026-12-05 on `main` at `d4324bf9`, found executing
[await-of-spawn-returning-option-segfaults](../archive/await-of-spawn-returning-option-segfaults.md).

## Repro

```turmeric
(defn spawn-gen [A] [x : A] : int
  (match (await (async (fn [] : (Option A) (Some x))))
    (Some v) 1
    (None) 0))
(defn main [] : nil (println (spawn-gen 5)))
```

```
error: '__fn_5' undeclared (first use in this function)
    __t205->__fn = (int64_t)(intptr_t)__fn_5;
```

What compiles: the same lambda called in place, not spawned
(`(let [f (fn [] : (Option A) (Some x))] (match (f) ...))`); a spawned lambda
in a generic function whose result is `A` or `int`, capturing `x` or not.
Only a spawned lambda whose result APPLIES the type variable fails.

## Root cause

Not traced.  The spawn fills the closure box's slot 0 with the lambda's base
name, `__fn_5`, which is never declared or defined -- presumably only the
monomorphized clone of a lambda with a `(Option A)` result is emitted, and the
`EX_ASYNC` path (`src/compiler/emit_expr.c`) names the unspecialized one.

The await-of-spawn fix leaves this shape alone on purpose: an application of
a type variable is not a concrete by-value aggregate, so `async_payload.h`
keeps the `int` read for it, as `main` does.

## Fix directions

- Find what names `__fn_N` for the call-in-place shape, and use the same
  spec-resolved name in the spawn's closure fill.
- Then decide the payload for the monomorph: inside a spec `(Option A)` is a
  concrete by-value sum, but the elaborator typed the await from the
  template, so the boxed representation would need the spec's view on both
  sides (async_payload.h's "both sides consult one predicate" rule).

## Fix (2026-12-10)

Two bugs in series.

1. **The undeclared thunk.** A lifted lambda whose result applies the
   enclosing generic's variable is generic-unsafe, and
   `emit_abi_fn_skip_generic` drops its base unless the ABI scan saw a
   carrier use of it. The spawn site names the base (no inner-closure
   clone is minted for a spawn), but `emit_abi_scan_expr` had no
   `EX_ASYNC` / `EX_AWAIT` arm. It now has both, and notes the spawned
   lambda's thunk as carrier-used (`emit_module.c`).
2. **A NULL `(None)`.** With the thunk emitted, a spawned `(None)` --
   the carrier word 0 -- crashed the await continuation's match, which
   the CPS backend lowered as `if (sv->tag == 1)` over the carrier pointer.
   `emit_match` (`emit_cps_ir.c`) now reads a carrier scrutinee's tag as
   `(sv ? sv->tag : 0)`, as the direct emitter's switch already did (SR2b).

Fixture: `generic-spawn-of-tyvar-sum-lambda` (Some / None / Result at int,
float, cstr and struct instances).

Not fixed, filed: the await's payload binder is typed `int` in a generic
-- [await-of-tyvar-payload-typed-int](../reported/await-of-tyvar-payload-typed-int.md).
