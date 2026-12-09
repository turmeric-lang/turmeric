# A Drop-instance payload matched out of a temporary `Option` is never dropped

**Severity: low-medium (a Drop instance that never runs, once per match).**
Filed 2026-11-30; found while checking
[closure-returning-affine-capture-drops-it-twice](../archive/closure-returning-affine-capture-drops-it-twice.md).
Not investigated beyond the repro.

## Repro

```turmeric
(defn mk-opt [k : int] : (Option Res) (Some (mk k)))   ; `Res`: ^affine, Drop
(defn use-opt [k : int] : int
  (match (mk-opt k)
    (Some r) (peek r)       ; `peek` takes `^borrow r`
    (None)   0))
```

`(use-opt 9)` returns 9 and the live `Res` count stays at 1: the arm's binder
`r` owns the payload of a temporary nothing else holds, borrows it, and the
arm ends without dropping it. No closure is involved.

The neighbouring shape with a CLOSURE payload is
[returned-sum-closure-payload-never-dropped](../archive/returned-sum-closure-payload-never-dropped.md).

## Why it matters next door

A let-bound lambda returning `(Some w)` over its Drop capture `w` used to
"work" by accident: the let dropped `w` with the env, and the match binder
never dropped it, so the count came out even. Since the let no longer drops a
capture its result may be (closure-returning-affine-capture-drops-it-twice),
that shape shows this leak instead.

## Fix direction

A match binder that takes an owning payload out of a scrutinee TEMPORARY is
the payload's owner, as a `let` local bound to the same value would be: drop
it at the arm's exit unless the arm moved it on. The scrutinee being a named
local (which keeps owning its payload) is the case to keep apart.
