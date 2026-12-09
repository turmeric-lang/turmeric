# `(:: e int)` on a nil-typed `e` compiles to invalid C

**Status: RESOLVED 2026-12-04.** `elab_ascribe` (`src/compiler/elab_types.c`)
refuses a `nil`-typed operand for any target but `nil`, `any`, a union or a
type variable:

```
error: `::` cannot read a `nil` as int: `::` reinterprets the value's word, and a `nil` has no value
note: give the expression a value of its own -- `(do e 0)`, or an `if` with both arms -- or drop the `::` if only the effect is wanted
```

Both engines refuse it, so the interpreter's `5` is gone too. The refusal is
wider than the scalar targets this report names: `(:: nil cstr)` and
`(:: nil (Option int))` were the same cc error ("void value not ignored as it
ought to be", "invalid initializer") and get the same message. `any` and
union targets are left alone -- they box the operand rather than reinterpret
it, and `nil` is a legitimate union member -- and so is a type-variable
target, which may yet be `nil`. Pinned by
`tests/fixtures/errors/ascribe-nil-to-scalar` and
`tests/fixtures/errors/ascribe-nil-atomically`. The owned-containers branch fixed this in
parallel; its `errors/ascribe-nil-typed-value-refused` and
`errors/ascribe-nil-atomically-refused` pin the same message against this
implementation.

**One spelling is kept and made to work: the `nil` literal at a pointer
type.** `(:: nil ptr<int>)` is the null pointer of that type, as a `nil`
literal argument at a `ptr<void>` parameter already was
([nil-argument-to-ptr-param-emits-void-expression](nil-argument-to-ptr-param-emits-void-expression.md)):
the ascription rewrites the literal to `0` the same way. A fixture relied on
it (`perform-arg-aggregate-and-pointer-shapes`), and that was the only
position it compiled in -- as a call argument or a `let` init it was the
`((void)0)` cc error on `main`. It now works in all three, on the compiler,
the interpreter and the JIT; pinned by
`tests/fixtures/ascribe-nil-literal-to-pointer`. Only the literal: a nil-typed
call at a pointer type is refused like any other.

**Severity:** low (a cc error with no Turmeric diagnostic in front of it;
engine disagreement -- the interpreter prints a value).

Found 2026-11-29 while fixing
[ilp32-tvar-float-payload-truncated](ilp32-tvar-float-payload-truncated.md);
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
