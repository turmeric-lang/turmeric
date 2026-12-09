# A match binder of a generic monomorph's wide struct field bound the box

**RESOLVED 2026-12-03** (found and fixed the same day, executing
owned-containers-plan P7, a global sum that holds a plain struct;
flag-independent).

**Severity: medium (cc refused a correct program).**

## Repro

```turmeric
(defstruct Pos [x : int y : int])
(defdata Hold [A] (Has Pos A) (Gone))
(defn main [] : int
  (let [h (Has (Pos 3 4) 5)]
    (println (match h (Has p v) (+ (. p y) v) (Gone) 0)))
  0)
```

```
error: invalid initializer
    tur_adt_Pos p_9 = __scrut->as.Has._0;
```

## Root cause

A generic defdata's by-value monomorph (`tur_adt_Hold__int`) stores a field
wider than a word as an `int64_t` pointer to a box (`types.c`, the
monomorph typedef keys off `adt_field_is_wide_box`). Both match-binder
emitters (`emit_expr.c`, the switch path and the single-constructor if-chain
path) asked `adt_field_is_inline_byval` of the GENERIC field's declaration,
which says a `Pos` is inline, and read the slot raw.

## Fix

`match_field_is_monomorph_wide_box` (`emit_expr.c`): in a monomorph-app
scrutinee of a parametric owner, a field whose resolved type is a wide box
is not inline, and the binder takes the B3 deref,
`*(tur_adt_Pos *)(intptr_t)(__scrut->as.Has._0)`. Pinned by
`tests/fixtures/generic-sum-wide-struct-field-match` (a two-constructor sum,
a one-constructor sum, a type argument instantiated at a struct).

The box itself has no owner yet:
[generic-sum-wide-struct-box-has-no-owner](../reported/generic-sum-wide-struct-box-has-no-owner.md).
