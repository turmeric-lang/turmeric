# A CPS match on a recursive by-value sum casts the boxed field to the struct

> **Resolved 2026-12-05** (fix direction 1). The CT_MATCH binder extraction in
> `emit_cps_ir.c` (`emit_match`) now applies the direct emitter's B3 rule to a
> by-value ADT field whatever the sum's own representation: a boxed self field
> is read as `*(tur_adt_St *)(intptr_t)__t->as.SCons._1`. Fixture
> `cps-match-copy-sum-recursive-field`. Fix direction 2 -- the non-`^copy` sum
> and a `^copy` walk that recurses after the `perform`, both refused at compile
> time -- was filed as (fixed 2026-12-05)
> [cps-recursive-sum-walk-in-performing-fn-refused](cps-recursive-sum-walk-in-performing-fn-refused.md).

**Severity: medium (the program does not build; no silent miscompile).**
Flag-independent, compiled path, CPS backend. Filed 2026-12-05 while fixing
`cps-match-binder-view-into-cps-call`.

## Repro

```turmeric
(defeffect Tick [] : int)
(defdata ^copy St (SNil) (SCons :int :St))
(defn len [xs : St] : int
  (let [_t (perform (Tick))] (match xs (SCons v rest) v _ 0)))
(defn main [] : int
  (println (handle (len (SCons 1 (SCons 2 (SNil)))) (Tick [] k) (resume k 0)))
  0)
```

`tur build` fails in the C compiler: `error: conversion to non-scalar type
requested`. The continuation after the `perform` reads the arm's binder as

```c
tur_adt_St rest_10 = (tur_adt_St)__t204->as.SCons._1;
```

`_1` is the boxed self field (the int64 word holding the node pointer), so a
cast to the struct is not C. The arm does not even use `rest`.

The same sum without `^copy` is evicted instead (`SIG-REJECT` on `len`'s
parameter, "this effect operation has no lowering here"), and logic.tur's
`Stream`, a `^copy` recursive sum that also holds a closure, takes the direct
dispatch (match_dk_ok's by-value-sum-with-drop-glue exit, since 2026-12-05)
and builds. Narrowing that exit to closure-holding sums sent `Stream` back to
this path and broke every logic-* fixture the same way, which is how this
was found.

## Root cause

The CT_MATCH arm's field extraction in `emit_cps_ir.c` reads a by-value ADT
field with a plain cast. A recursive by-value sum stores its self field
boxed, a word the direct emitter reads with `*(tur_adt_St *)(intptr_t)(...)`
(B3) or borrows as `const tur_adt_St *` (SR4,
`emit_type_is_byval_recursive_carrier` / `type_struct_pass_by_ptr`).

## Fix directions

1. Give the CT_MATCH binder extraction the direct emitter's B3 rule for a
   field `match_field_is_boxed` reports: deref the box (or borrow it and
   register the binder with `emit_pbp_push`; a CPS atom of a registered
   binder already reads `(*rest)`).
2. Then revisit the non-`^copy` `SIG-REJECT`: a recursive by-value sum
   parameter of a performing function, a plain list walk.
