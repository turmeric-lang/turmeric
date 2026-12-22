# A performing lambda that captures a generic sum's value is refused

**Severity: low (false refusal, compile error).** Flag-independent, compiled
path; `tur --interpret` runs it. Filed 2026-12-13. This is why the one-lambda
form of
[let-bound-sum-payload-captured-by-lambda-leaks](let-bound-sum-payload-captured-by-lambda-leaks.md)
item 2 "does not compile on the CPS backend at all".

## Repro

```turmeric
(defeffect Ask [] : int)
(defn lam-perf-opt [k : int] : int
  (let [o (Some k)
        g (fn [] : int (+ (perform (Ask)) (match o (Some v) v (None) -1)))]
    (g)))
(defn main [] : int
  (println (handle (lam-perf-opt 3) (Ask [] r) (resume r 100)))   ; 103
  0)
```

`tur build` fails with `error: this effect operation has no lowering here`.
`TUR_TRACE_EVICT=1` prints `[EVICT] SIG-REJECT eff=1 __fn_7` (the lambda),
then `SIG-TAINT` for `lam-perf-opt` and `main`. `(Option Pt)` fails the same
way.

The same lambda compiles when its capture is an `int`, a concrete struct
`(defstruct Pt ..)`, or a non-generic `(defdata Box (B int) (E))`.

## Root cause

A capturing lambda that performs is admitted only when every capture passes
the kind whitelist in `fn_sig_ok` (`src/compiler/emit_cps_ir.c:3998`). A
generic sum's instance fails it: as a `TY_ADT` whose def has type parameters
(`emit_cps_ir.c:4064`), or as a `TY_APP`, which the switch's `default`
refuses. The comment there is about a monomorph clone's spec-suffixed env
layouts. `(Option int)` has no type variable, though, so it has one layout,
just as a concrete struct does.

## Fix directions

- Admit a concrete application (no unresolved type variable,
  `type_app_is_concrete_adt`) as a capture, as `sig_slot_ok`'s SR2b case
  admits a concrete carrier sum. Keep refusing one that carries a type
  variable.
- Workaround: bind what the lambda reads before it, `(let [o (Some k) x (match
  o (Some v) v (None) -1) g (fn [] : int (+ (perform (Ask)) x))] (g))`. That
  compiles today.
