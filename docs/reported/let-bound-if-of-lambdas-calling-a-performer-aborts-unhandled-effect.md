# A `let`-bound `if` of two lambdas whose condition calls a performing function aborts: "unhandled effect"

**Status: open.** Not started. Found 2026-12-23 by the ownership generator
(`tools/spike/owned-fuzz.py`, seed 70, program 102), with no flag; reduced
by hand.

**Severity:** medium (a program that builds with no message aborts at run
time, no flags needed).

## Repro

```turmeric
(defeffect Ask [n : int] : int)
(defn u1 [p : int] : int (perform (Ask p)))
(defn u2 [p9 : int] : int
  (let [f : (fn [int] int) (if (> (u1 0) 2)
                             (fn [x : int] : int (+ x 1))
                             (fn [x : int] : int (+ x p9)))]
    (f p9)))
(defn main [] : int
  (println (handle (u2 4) (Ask [n] r) (resume r (+ n 30))))
  0)
```

`tur build` prints nothing. The program prints nothing and aborts:

```
tur: unhandled effect: Ask (tag 2)
```

Expected `5`: the handler resumes with 30, so the first lambda is chosen.
`--enable=owned-sig` changes nothing.

## What decides it

| Change | Result |
| --- | --- |
| bind the call first: `(let [c (u1 0) f (if (> c 2) (fn ...) (fn ...))] ...)` | runs, prints `5` |
| perform in the condition itself: `(if (> (perform (Ask 0)) 2) (fn ...) (fn ...))` | compile error: "this effect operation has no lowering here: the enclosing function left the CPS backend's supported subset" |
| the branches are function names, `(if (> (u1 0) 2) inc dbl)` | the same compile error, reported at the `perform` in `u1` |

So the compiler knows this `let` takes `u2` out of what the effect backend
lowers, and says so in the two neighbouring shapes. With two lambdas as the
branches and the performing call in the condition, nothing is said, `u2` is
emitted directly, and its call to `u1` runs with no handler in reach.

## Root cause

Not looked for. The error of the neighbouring shapes comes from the check
that a function left to the direct emitter holds no `perform`; `u2` holds
none itself, it calls a function that does. `TUR_TRACE_EVICT=1` names the
form that evicted a function.

## Fix directions

- Lower the shape: a `let` whose value is an `if` of two lambdas is the
  shape `(let [c ...] ...)` already runs, with the condition bound first.
- Failing that, refuse it as the neighbours are refused: a function left to
  the direct emitter that calls a function that performs is a compile error,
  not an abort at run time.

Related:
[cps-local-fn-alias-or-lambda-called-in-place-refused](cps-local-fn-alias-or-lambda-called-in-place-refused.md)
(the refusals of this family) and
[handler-value-clause-without-resume-unhandled-effect](handler-value-clause-without-resume-unhandled-effect.md)
(another route to the same abort).
