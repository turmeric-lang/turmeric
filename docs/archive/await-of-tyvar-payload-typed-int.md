# In a generic, `await` of a type-variable payload is typed `int`

**Severity: medium (silent wrong value on the compiled path; the interpreter
is right).** Flag-independent.

**Resolved 2026-12-10.** See Fix below.

## Repro

```turmeric
(defn spawn-a [A] [x : A] : int
  (let [y (await (async (fn [] : A x)))]
    (println y)
    1))
(defn main [] : int
  (spawn-a 7.1)
  (spawn-a "hi")
  0)
```

```
4619679907765970534      ; compiled: the float's bits
93867371803076           ; compiled: the cstr's address
7.1                      ; --interpret
hi
```

The same with an applied variable: a binder of
`(match (await (async (fn [] : (Option A) (Some x)))) (Some v) ...)` is an
`int`, and so is `e` in `(Err e)` of a `(Result A cstr)` payload -- a
`cstr` that prints as a number. Returning the await as `A` is refused
(TUR-E0709, "returns int").

## Root cause

`elab_await` (`src/compiler/elab_concurrent.c`) types the await at the
thunk's declared result only when it rides the slot as a word
(`elab_async_payload_rides_slot`: concrete scalars, cstr, raw pointers) or
is a boxed by-value aggregate (`async_payload_is_boxed`). A type variable,
or a sum applied to one, is neither, and falls back to `TYPE_INT`. In a
monomorph the value is a float or a string, read back as an int.

## Fix directions

- Type the await at the payload when it is a type variable (the carrier
  word is what `A` is in the base, and the spec's `A := float` read
  reinterprets it like the float scalar case does), and at `(Option A)` /
  `(Result A E)` when the base thunk returns the carrier -- then the spec
  must read the boxed carrier sum, not a by-value `(Option float)`
  (async_payload.h's "both sides consult one predicate" rule).

## Fix

2026-12-10, in two steps.

1. A bare `A`: `elab_await` types the await at the thunk's `A`; the direct
   and CPS await readers resolve it through the monomorph (a float from its
   bits, a cstr, a bool); and when the monomorph makes `A` a by-value
   aggregate, the spawn's wrapper calls the base thunk on the carrier and
   copies the struct out of the env's capture box into a box of its own
   (`emit_expr.c` EX_ASYNC `apl_tyvar_boxed`). Fixture
   `await-of-tyvar-payload`.
2. A sum applied to one, `(Option A)` / `(Result A E)`: `elab_await` types
   the await at it too. Every monomorph spawns the BASE thunk, which
   returns the carrier sum; the spawn's wrapper bridges that word to the
   monomorph's by-value sum (`emit_carrier_bridge`, CK_CARRIER ->
   CK_CONCRETE) in a box of its own, so the slot holds what both await
   readers already read for a boxed by-value payload (async_payload.h's one
   predicate, applied to the resolved type). A zero word is a nullary arm
   (SR2b), not a missing box: only a panic skips the box. Fixture
   `await-of-applied-tyvar-payload`.

The base thunk's own carrier box (the `Some`/`Ok` it constructs) is still
not freed after the bridge copies it -- a thunk may return a sum it does
not own, so the wrapper cannot free it blindly. That is the
[carrier-sum-option-boxes-have-no-owner](../reported/carrier-sum-option-boxes-have-no-owner.md)
family.
