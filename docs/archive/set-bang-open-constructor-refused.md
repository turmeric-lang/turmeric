# `set!` refuses a bare generic constructor for a typed binding

**Severity: low (a spurious type error; an ascription works around it).**
Flag-independent. Found 2026-12-02 while executing owned-containers-plan P7
(the struct-key Set and Map probes). **RESOLVED 2026-12-03** (see Fix,
below).

`(set! xs (vec-new))` with `xs : (Vec int)` is refused: the constructor's
result is `(Vec A)` with `A` open, and `set!` compares it to the binding's
type with `type_eq` instead of letting the binding fix `A`, as an annotated
`let` does. The same holds for `(mutmap-new)`, `(map-new)`, `(set-new)` and
any other constructor whose type arguments only the destination decides.

## Repro

```turmeric
(def ^mut xs : (Vec int) (vec-new))
(defn main [] : int
  (vec-push! xs 1)
  (set! xs (vec-new))   ; error: set!: value type (Vec A) does not match
                        ; binding type (Vec int)
  (println (vec-len xs))
  0)
```

A `^mut` local annotated `(Vec int)` is refused the same way. The definition
itself, `(def ^mut xs : (Vec int) (vec-new))`, and `(let [ys : (Vec int)
(vec-new)] ...)` are accepted; `(set! xs (:: (vec-new) (Vec int)))` works.

Under `--enable=owned-containers` a container place's `set!` is rewritten
through a `let` before this check, so the same program compiles with the
flag on and not without it.

## Root cause

`src/compiler/elab_forms.c`, the end of the `set!` elaboration: `if
(!type_eq(value->type, b->type))` reports the mismatch. The annotated-`let`
path (`elab_forms.c`, the `type annotation does not match initializer`
check) asks `applied_type_conflict` instead, which lets an open argument
match a ground one.

## Fix directions

1. Accept a value whose type matches the binding's with its open type
   variables bound -- the same head, every ground argument equal -- and
   elaborate it with the binding type as the expected type
   (`e->expected_type`), as `::` does, so a return-resolved instance or
   specialization sees `int`.
2. Narrower: when the value form is a call to a constructor whose result
   type is open, wrap it in `(:: v T)` with `T` from `type_to_form` of the
   binding type. Only for an application type; never for a value whose type
   is already ground, or the ascription becomes an unchecked cast.

## Fix

2026-12-03, fix direction 1: the `set!` elaboration in
`src/compiler/elab_forms.c` pushes the binding's type onto
`e->expected_type` while it elaborates the value, when that type is an ADT
or a type application -- as an annotated `let` does for its initializer.
A constructor whose type arguments only the destination decides takes them
from it, so the value arrives already ground and the `type_eq` check is
unchanged: a real mismatch, `(set! o (Some 7.1))` into `(Option int)`, is
still refused.

It also closed the same refusal for `None`, which the report did not name:
`(set! o None)` for an `(Option Pos)` or `(Option int)` global or `^mut`
local was refused as "value type Option does not match binding type".

A store into a struct field, `(set! (.sel s) None)`, had the same
refusal ("value type Option does not match field type"); `elab_set_field`
pushes the field's type the same way.

Pinned by `tests/fixtures/set-bang-open-constructor` (flag off: `None` into
an `(Option Pos)` and an `(Option int)` global and an `(Option Pos)` local,
`(vec-new)` into a `(Vec int)` global, `(mutmap-new)` into a local, `None`
into a struct local's field).
