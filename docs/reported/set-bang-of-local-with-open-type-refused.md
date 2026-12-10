# `set!` refuses a local whose type still has an open type variable

**Severity: low (an expressiveness hole; a refusal, never wrong code).**

**Narrowed 2026-12-10:** the filed repro is fixed. `set!` now grounds a
value that is a local bound to a return-only generic call
(`ng_open_poly_local`: `(vec-new)`, `(mutmap-new)`, `(Err x)` with the
other argument open) at the binding's type, through
`elab_ground_open_poly_local` (`elab_forms.c`, the `set!` elaborator), as a
call argument already was; fixture `set-bang-of-open-container-local`.
**Left:** a local whose open variable comes from an ARGUMENT's open type --
`(let [v (Some (vec-new))] (set! cur v))` with `cur : (Option (Vec int))`
-- is still refused without the flag (`(Option (Vec A))`); grounding it
needs the inner `(vec-new)` retyped too, not just the outer call. Under
`--enable=owned-containers` the sum place's ascription accepts it.
Flag-independent, both engines. Found 2026-12-03 while executing
owned-containers-plan P7 (an optional-container global), when a probe built
the global's new value in a `let` first.

A `let` local bound to a constructor whose type arguments only a later use
could decide -- `(vec-new)`, `(Some (vec-new))` -- keeps the open variable in
its type: `(Vec A)`, `(Option (Vec A))`. Handing it to a `set!` of a binding
whose type closes the variable is refused, although the same value written
inline in the `set!` is accepted (the `set!` elaborates it against the
binding's type, set-bang-open-constructor-refused) and an ascription of the
local, `(:: v (Vec int))`, is accepted too.

## Repro

```turmeric
(def ^mut cur : (Vec int) (vec-new))
(defn main [] : int
  (let [v (vec-new)]
    (set! cur v))          ; error: set!: value type (Vec A) does not match
  (println (vec-len cur))  ;        binding type (Vec int)
  0)
```

`tur check`, `tur run` and `tur --interpret` all print the error. The
workaround is an annotation on the local, `(let [v (:: (vec-new) (Vec int))]
...)`, or writing the constructor inline in the `set!`.

## Root cause

`elab_forms.c` (the `set!` elaborator, the `type_eq(value->type, b->type)`
check after the value is elaborated): an exact comparison. The local's type
variable is never unified with the binding's type, as a call argument's or
an annotated `let`'s would be.

## Fix directions

- When the value's type has variables the enclosing signature does not
  declare (an open constructor's), unify it with the binding's type before
  the comparison, and close the local's type with the result -- as a call
  argument does for its parameter.
- Or have the `let` keep such a local's type open for a later use to close,
  the way an unannotated `^mut` cell's type is settled by its first `set!`.
