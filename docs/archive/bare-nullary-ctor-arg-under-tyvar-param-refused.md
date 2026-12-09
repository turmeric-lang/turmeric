# A bare nullary constructor was refused under a type-variable parameter

**RESOLVED 2026-12-03** (found and fixed the same day, executing
owned-containers-plan P7; flag-independent).

**Severity: medium (a correct program was refused).**

## Repro

```turmeric
(defn main [] : int
  (let [v : (Vec (Option int)) (vec-new)]
    (vec-push! v (None))
    (println (vec-len v)))
  0)
```

```
error [TUR-E0001]: function 'vec-push!' arg 2: expected (Option int), got Option
```

`(none)` and `(Some 3)` were accepted in the same place, and so was
`(None)` bound to an annotated local first. A user defdata's nullary
constructor, `(Empty)` of `(defdata Slot [A] (Full A) (Empty))`, was refused
the same way, and so was the second argument of `(keep (Some 3) (None))`
for `(defn keep [A] [x : A y : A] : A y)`.

## Root cause

A nullary constructor of a parametric sum takes its application from the
expected type when that is one already (the constructor call's own
elaboration). Under a parameter typed by a bare type variable, `vec-push!`'s
`[v : (Vec A) x : A]`, it is not: the argument is elaborated before its
siblings ground `A`, so it is built at the bare sum, `Option`, and the
argument check in `elab_call.c` then compared that with the grounded
`(Option int)` and refused it. The branch beside it,
vec-literal-option-none-after-some-mistyped, grounds a nullary GENERIC
CALL, `(none)`, the same way, but it only took an argument typed as an
application.

## Fix

`elab_call.c`: when the argument is a bare nullary constructor of a
parametric sum (`ng_bare_nullary_ctor`: no fields, no GADT result
annotation) and the siblings ground the parameter to an application of
that same sum, the constructor is that application -- it has no field to
disagree with. Pinned by `tests/fixtures/bare-nullary-ctor-arg-under-tyvar-param`
(an Option, a user defdata at an int and at a struct, a second argument of
a generic function).
