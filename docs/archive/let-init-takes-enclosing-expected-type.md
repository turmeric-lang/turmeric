# A `let` init takes the type expected of the `let` itself

**Severity: medium (a spurious type error in ordinary code; an annotation on
the local works around it).** Flag-independent, every engine. Found
2026-12-04 while probing owned-containers-plan P5 with a matrix program.
**RESOLVED 2026-12-04** (see Fix, below).

A function whose declared result is not a scalar pushes that type on the
expected-type channel for its body, so a generic call whose type variable
lives only on its result -- `(vec-new)`, `(map-new)` -- can take it. The
`let` form handed the channel on to its initialisers unchanged, so every
unannotated scratch constructor bound by a `let` in such a function took the
function's result type, whether or not it had anything to do with the
result.

## Repro

```turmeric
(defn lengths [] : (Vec int)
  (let [s   (vec-new)
        out (vec-new)]
    (vec-push! s 2.5)          ; error [TUR-E0001]: function 'vec-push!'
    (vec-push! out (vec-len s)); arg 2: expected int, got float
    out))
```

The same refused every row of a matrix builder:

```turmeric
(defn zeros [r : int c : int] : (Vec (Vec float))
  (let [m (vec-new)]
    (let [row (vec-new)]
      (vec-push! row 0.5)      ; expected (Vec float), got float
      (vec-push! m row))
    m))
```

## Root cause

`elab_let` (`src/compiler/elab_forms.c`) set `e->expected_type` for an
init only when the binding carried an annotation (or, for a bare parametric
constructor, a use site found by look-ahead); otherwise the init was
elaborated under whatever the enclosing form had set -- for a function body,
its declared result. `elab_fns.c` already declined to push a scalar result
for exactly this reason (rank2-result-only-tyvar-pinned-to-first-argument),
and a call argument clears the channel, but a `let` init did not.

## Fix

An unannotated init keeps the enclosing expected type only when its local is
the `let`'s value -- the body's last form names it, directly or through the
tail of a `do`, an `if` or an inner `let` (`let_tail_is_name`). Every other
unannotated init is elaborated with no expected type.

The first cut cleared the channel for every unannotated init, on the theory
that a returned local gets the result type from the return check anyway. It
does not get it soon enough: a group-by builder that returns
`g = (mutmap-new)` reads `(mutmap-get g ...)` and pushes onto the element
before the return, and those reads need the element type the result supplies.
So the local the `let` hands back keeps the channel, and only the scratch
locals lose it.

Fixture `let-init-ignores-return-type` (each repro, plus the shapes that
must keep working: an empty `(vec-new)`, `None` and `(map-new)` returned as
the value, a group-by map, and a returned local reached through `do`, `if`
and an inner `let`).
