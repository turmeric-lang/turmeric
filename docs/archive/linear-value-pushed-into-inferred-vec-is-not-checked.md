# A linear value pushed into a `(vec-new)` whose type is inferred is not checked

> Status: resolved 2026-12-24. The push that fixes an inferred container's
> element to a linear type is TUR-E0110. See "Resolved" below.

**Severity:** medium (a silent leak in a program the linearity check accepted).

Since 2026-11-28 a linear argument to a type parameter that reaches no field
-- `(Vec H)` -- is TUR-E0110
([linear-value-in-a-generic-container-is-not-checked](linear-value-in-a-generic-container-is-not-checked.md)).
That holds when the vector's type is written. When it is inferred from a later
push, the check never sees it. Found 2026-12-15 measuring `^linear` against
`^affine` + `Drop` for tur-manifold's `Solid`; verified on `main` at
`08a1894`.

## Repro

```turmeric
(defopaque ^linear H :int)
(defn h-new [n : int] : H
  ```c
  #include <stdlib.h>
  int64_t *p = malloc(sizeof *p); *p = n; return (intptr_t)p;
  ```)

(defn inferred-temp [] : int
  (let [v (vec-new)]
    (vec-push! v (h-new 1))
    (vec-len v)))                    ; compiles, leaks

(defn inferred-bound [] : int
  (let [v (vec-new)
        h (h-new 1)]
    (vec-push! v h)                  ; h counts as consumed
    (vec-len v)))                    ; compiles, leaks

(defn written [] : int
  (let [v : (Vec H) (vec-new)]
    (vec-push! v (h-new 1))
    (vec-len v)))                    ; TUR-E0110, as intended
```

`tur check` reports only `written`. The same holds with any linear opaque; in
turmeric-spices it is `(let [v (vec-new)] (vec-push! v (cube ...)) ...)`
with tur-manifold's `Solid`.

## Root cause

`elab_check_linear_phantom_slot` runs on a `let` init's type when the binding
is elaborated (`src/compiler/elab_forms.c:5871`). For `(vec-new)` that type is
still `(Vec ?a)`; the push that later unifies `?a` with `H` happens after the
check, and nothing re-runs it.

## Fix directions

1. Re-check the phantom slot when a binding's type is finalized (end of the
   enclosing defn, after unification), not at the `let`.
2. Or check at the call: a linear argument whose parameter type is a type
   variable that is a phantom slot of another argument's container type
   (`vec-push!`'s `v : (Vec A)`, `x : A`) is TUR-E0110 at the push.

## Resolved (2026-12-24)

Fix direction 2, at the place the type is fixed. A generic call that grounds
an argument local's open type -- `(vec-push! v (h-new 1))` turning `v` from
`(Vec ?a)` into `(Vec H)` -- rewrites the binding's type in
`elab_call_fn_inner` (`src/compiler/elab_call.c`, the forwarding loop under
`generic-local-takes-callee-tyvar-name`). That rewrite now runs
`elab_check_linear_phantom_slot` on the new type, so both `inferred-temp` and
`inferred-bound` above are TUR-E0110 at the push, with the same message
`written` gets at its `let`.

Pinned by `tests/fixtures/errors/linear-pushed-into-inferred-vec`.
