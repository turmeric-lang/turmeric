# A performing lambda that captures a generic sum's value is refused

> Status: resolved 2026-12-25.

**Severity: low (false refusal, compile error).** Flag-independent, compiled
path; `tur --interpret` runs it. Filed 2026-12-13. This is why the one-lambda
form of
[let-bound-sum-payload-captured-by-lambda-leaks](../reported/let-bound-sum-payload-captured-by-lambda-leaks.md)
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
the kind whitelist in `fn_sig_ok` (`src/compiler/emit_cps_ir.c`). A
generic sum's instance failed it: as a `TY_ADT` whose def has type parameters,
or as a `TY_APP`, which the switch's `default` refused. The comment there is about a monomorph clone's spec-suffixed env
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

## Fix (2026-12-25)

The whitelist has a `TY_APP` case: a concrete application
(`type_app_is_concrete_adt`, and no unresolved type variable) is admitted, as
a concrete struct is. One that carries a type variable still is not. In the
repro and every probe the capture was a `TY_APP`; the `TY_ADT` test on a def
with type parameters is unchanged.

`(Option int)`, a `None`, `(Option float)`, `(Result int cstr)`, `(Option
Pt)` and a recursive `(Tree int)` run as captures, with the lambda called
once, called twice, or written at the call and handed to a callee, and match
`--interpret` and `tur jit`. A `^multishot` handler that resumes twice runs
the lambda twice over the one env (the interpreter does not run that case:
a resume through a lambda call is outside its multi-shot path).

Fixtures: `tests/fixtures/cps-performing-lambda-captures-generic-sum`
(leak-checked) and `cps-performing-lambda-captures-generic-sum-kept`
(compiled only; the shapes below and the multi-shot ones).

## Left over

- A capture whose payload is boxed, `(Some (Pt k 2))`, leaks the 16-byte
  box. LSan reports one fewer than the calls made: nothing for one call, 16
  bytes in one allocation for two, 32 in two for three. That is the
  one-lambda form of
  [let-bound-sum-payload-captured-by-lambda-leaks](../reported/let-bound-sum-payload-captured-by-lambda-leaks.md),
  which could not be measured while this refusal stood.
- A heap sum's nodes (`(Tree int)`) are freed by nothing, with or without the
  lambda and on the direct path too: 120 bytes a call for the fixture's
  five-node tree.

