# A let-bound partial application captured by a lambda that is handed on leaks its env

**Severity:** low (24 bytes a call, on the CPS backend). Filed 2026-12-25,
left over from
[pap-inlined-let-binding-captured-by-later-init-undeclared](../archive/pap-inlined-let-binding-captured-by-later-init-undeclared.md).
Before that fix these programs did not compile.

## Repro

```turmeric
(defn add [a : int b : int] : int (+ a b))
(defn call1 [f : (fn [int] int) x : int] : int (f x))
(defn inner [n : int] : int
  (let [k (add n)]
    (let [j (fn [x : int] : int (k x))]
      (call1 j 10))))
(defn main [] : int
  (println (inner 5))
  0)
```

Prints `15`. Built with `TUR_CC_FLAGS="-fsanitize=address -g"` and run with
`ASAN_OPTIONS=detect_leaks=1`: `24 byte(s) leaked in 1 allocation(s)`, the env
of `(add n)`. The same with `j` as a sibling binding, and with the lambda
written at the call. Clean shapes, for comparison:

- `(fn [b : int] : int (add n b))` in `k`'s place -- a lambda, not a partial
  application;
- `k` handed to `call1` itself, with no `j`;
- `j` called directly (`(j 10)`), where the function is not CPS-lowered.

## Root cause

`inner` is lowered by the CPS backend (`call1` calls its function parameter).
There a let-bound closure's env is freed through the reap list when
`cps_closure_env_freeable` (`src/passes/cps_ir.c`) admits it, and that asks
`closure_let_binding_escapes_reaped`: `k` is captured by `j`, and `j` is
handed on, so `k` reads as escaping. For a lambda in `k`'s place the
capturing env owns it instead (`Binding.owned_by_capture`); a partial
application is not given that mark.

## Fix directions

- Give a let-bound partial application `owned_by_capture` under the rule a
  lambda has, so `j`'s env drops it.
- Or reap it at the outermost DK entry when the capturing lambda is itself
  reaped there (`j` is: `__dk_reap_closure`).

`tests/fixtures/pap-partial-application-captured-by-later-init` runs the
shapes; add `requires.leak-check` to it when this is fixed.

## With `--enable=owned-sig` (measured 2026-12-26): the same, and nothing is said

`tests/fixtures/pap-partial-application-captured-by-later-init` leaks 72
B in 3 allocations with the flag and with none, and the flag prints no
ownership warning for it. Not touched by the ownership work so far; it
is on that plan's list of leaks with nothing said
([owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md),
"Order of work").
