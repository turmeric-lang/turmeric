# A match binder of a constructor literal over a type parameter is typed `int`

> Status: resolved 2026-12-24. A constructor literal whose field fixes a
> parameter to the enclosing signature's own type variable is typed as the
> application, open in the parameters it leaves. See "Resolved" below.

**Severity: low-medium (a false rejection, TUR-E0001).** Found 2026-12-14
while writing probes for the unascribed-`Ok` scope drop
([sum-local-of-closure-struct-leaks](../reported/sum-local-of-closure-struct-leaks.md)).
Reproduces on the session baseline `84906ce4`, compiled and `--interpret`
alike, flag-independent.

## Repro

```turmeric
(defn g [A] [x : A d : A] : A
  (match (Ok x) (Ok v) v (Err e) d))
(defn main [] : int
  (println (g 3 0))
  0)
```

```
error [TUR-E0001]: match: arm types are incompatible -- expected int (from
earlier arm), got tyvar
```

`v` should be `A`; it is typed `int`. The same happens with a user
two-parameter `defdata` (`(defdata Ei [A B] (Lf A) (Rt B))`,
`(match (Lf x) (Lf v) v (Rt w) d)`), with the scrutinee let-bound first, and
from the other side (`(match (Err x) (Ok v) d (Err e) e)` types `e` as
`int`). It does not happen when:

- the constructor leaves no parameter open: `(match (Some x) (Some v) v
  (None) d)` is accepted;
- the scrutinee is ascribed: `(match (:: (Ok x) (Result A int)) ..)` is
  accepted;
- the function is not generic: `(match (Ok s) (Ok v) v (Err e) "x")` with
  `s : cstr` types `v` as `cstr`.

## Root cause (likely, not confirmed)

The constructor binder's type comes from the scrutinee's type arguments in
`elab_match` (`src/compiler/elab_structs.c`, the defdata-field branch near
the `fmap-over-underdetermined-constructor-is-a-defless-shell` comment).
That branch demotes a field whose instantiated type is a type variable marked
`open_slot` to the field's kind -- meant for the parameter the constructor
left open (`E` of `(Ok x)`). Here the KNOWN parameter's slot seems to reach
it as an open-slot variable still bound to `A` through the substitution, so
it is demoted too: the check runs before the variable is resolved.

## Fix directions

- Resolve the instantiated field type through the current substitution
  before the `open_slot` test, so a slot bound to the function's own `A`
  keeps `A`.
- Pin `g` above, the `Err`-side twin and the two-parameter `defdata` in a
  fixture, on both engines.

## Resolved (2026-12-24)

The likely cause above was not the cause. The binder was never demoted by the
`open_slot` test: the scrutinee had no application to read `A` from at all.
`(Ok x)` with `x : A` fixes `A` to a type variable, and the constructor call
(`src/compiler/elab_call.c`, the open-parameter typing under
`fmap-over-underdetermined-constructor-is-a-defless-shell`) typed the literal
as the application `(Result A E)` only when a field fixed a parameter to a
CONCRETE type. With nothing concrete it fell back to the bare `Result`, and
`elab_match` then typed the binder as the field's kind, `int`.

A parameter fixed to the enclosing signature's own type variable now counts
as fixed, as a concrete one does, so the literal is `(Result A E)` with `E`
open, and the binder is `A`. A `^construct` template (stdlib `ok`, `some`)
keeps the old typing; the emitter types its body from the spec's result.

Pinned by `tests/fixtures/generic-ctor-literal-match-binder`: `g` above, the
`Err`-side twin, the let-bound scrutinee, the two-parameter `defdata` from
both sides, a by-value struct at `A`, and a second signature variable, at
`int`, `float` and `cstr`, on both engines.
