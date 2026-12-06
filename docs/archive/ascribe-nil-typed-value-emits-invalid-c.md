# `(:: e int)` on a nil-typed `e` compiles to invalid C

> Status: resolved 2026-12-06 -- `elab_ascribe` refuses a `nil` operand for
> every target with a word (a pointer target keeps `nil` as its null).
> Fixtures: `errors/ascribe-nil-typed-value-refused`,
> `errors/ascribe-nil-atomically-refused`.

**Severity:** low (a cc error with no Turmeric diagnostic in front of it;
engine disagreement -- the interpreter prints a value).

Found 2026-11-29 while fixing
[ilp32-tvar-float-payload-truncated](../archive/ilp32-tvar-float-payload-truncated.md);
not a TVar defect -- it is on `main` before that change too.

## Repro

```turmeric
(defn main [] : int
  (println (:: (when true 5) int))
  0)
```

`tur run`: `error: invalid use of void expression` from cc. `tur --interpret`
prints `5` (`when`'s body value, which its `nil` type does not admit).

The same through `atomically`, whose result variable is only declared for a
non-nil block:

```turmeric
(defn main [] : int
  (println (:: (atomically (stm (println 1))) int))
  0)
```

`tur run`: `error: '__t202' undeclared`. `tur --interpret` prints `1`, then `0`.

## Root cause

`elab_ascribe` (`src/compiler/elab_types.c`) accepts a `nil`-typed operand for
a scalar target. A `nil` has no word to reinterpret, so the emitter has nothing
to ascribe: the plain form ascribes a `void` expression, and EX_ATOMICALLY
(`src/compiler/emit_expr.c`) declares its result variable only when
`result_type.kind != TY_NIL`, so the ascription names a temp that was never
declared.

## Fix directions

- Refuse it in `elab_ascribe`, beside the `any` refusal there: "`::` cannot
  read a `nil` as `int`: it has no value", naming `(do e 0)` or a typed body.
  Then the interpreter's `5` goes too, which is the point -- `when`'s type
  says there is no value.
- A fixture under `tests/fixtures/errors/` for both spellings.
