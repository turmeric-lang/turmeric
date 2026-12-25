# A performing function that returns a function value is refused

> Status: resolved 2026-12-25. A curried result was refused until later the
> same day:
> [cps-performing-fn-returning-curried-fn-refused](cps-performing-fn-returning-curried-fn-refused.md).

**Severity: low (false refusal, compile error).** Flag-independent, compiled
path; `tur --interpret` runs it. Filed 2026-12-13, looking for a fixture for
[closure-sum-field-handed-out-leaks](../reported/closure-sum-field-handed-out-leaks.md)'s
"a continuation resumed twice hands one closure out twice" case.

## Repro

```turmeric
(defeffect Ask [] : int)
(defn mk-perf [k : int] : (fn [int] int)
  (let [n (perform (Ask))]
    (fn [x : int] : int (+ x k n))))
(defn main [] : int
  (println ((handle (mk-perf 2) (Ask [] k) (resume k 10)) 1))   ; 13
  0)
```

`tur build` fails with `error: this effect operation has no lowering here` at
the `perform`, and `error: this handle has no lowering here` in `main`.
`TUR_TRACE_EVICT=1` prints `[EVICT] SIG-REJECT eff=1 mk-perf` and
`[EVICT] SIG-TAINT eff=1 main`. A named function as the result is refused the
same way: `(if (> n k) inc (fn [x : int] : int x))`.

## Root cause

`fn_sig_ok` (`src/compiler/emit_cps_ir.c`) admitted three kinds of result:

- one that crosses the DK slot (`sig_slot_ok` -> `slot_ty`, `emit_cps_ir.c:93`);
- a boxed aggregate (`slot_box_ty`);
- a carrier handle (`fn_carrier_ret_ok`).

`slot_ty` lists the scalars, `cstr`, `ptr<void>` and a handler, but not
`TY_FN`. A plain `(fn [int] int)` is still one word in C. The direct emitter
spells such a function `static void * mk(...)`, returning the headered env, or
a static box for a named function. An evicted function has no lowering for
its `perform`, so the program does not build.

## Fix directions

- Admit a boxed, non-fat `TY_FN` result in `fn_sig_ok`, crossing the slot as
  the pointer word it is, as `TY_PTR_VOID` does. A `^fat` or rank-2 result
  (`tur_poly_fn_t`, two words) stays out, or takes the boxed-aggregate tier.
- Once it compiles, the multi-shot question follows. Under a `^multishot`
  handler, a function that performs and then returns a fresh lambda hands out
  the same env once per resume. `fn_tail_may_suspend`
  (`src/compiler/elab_fns.c`) already keeps such a function from being stamped
  `returns_fresh_closure`, so the caller does not free it: a leak, not a double
  free. This repro, under a multi-shot handler, is the fixture that pins that
  rule, which today has none.

## Fix (2026-12-25)

Two refusals, one behind the other.

- **The result type.** `fn_sig_ok` admits a function-value result
  (`fn_value_ret`). It reads the type off the binding
  (`Binding.type.as.fn.result_full_type`), the one the forward declaration
  is spelled from, and admits it when that is a boxed closure: `void *` in C.
  `FnDef.return_type`, the annotation, does not carry the `boxed` bit. The
  entry wrapper spells its result `void *` to match; it read the annotation
  as the int64 carrier, which was "conflicting types" for
  `(defn app2 [f : (fn [int] (fn [int] int)) x : int] : (fn [int] int) (f x))`.
- **A capturing lambda as the result.** With the type admitted, the repro
  was evicted for `unsupported form: EX_CLOSURE (capturing closure)`:
  `cps_tail` (`src/passes/cps_ir.c`) took a capturing lambda as a leaf only
  for a shift receiver or an effect payload, since anywhere else its env has
  no owner on that path. As the function's result (`KK_RET`) the env goes to
  the caller, as on the direct path, so that case is admitted, built as
  `cps_bind` builds one and never reaped.

A named function, a parameter handed back, one of two lambdas, a float or
`cstr` capture and a result called inside the `handle` all run, and match
`--interpret` and `tur jit`.

Pinned by `tests/fixtures/cps-performing-fn-returns-fn-value`. Its last
cases are the multi-shot ones this report was filed looking for. `mk-perf`
builds its lambda after the perform, so `(handle ((mk-perf 2) 1) (Ask []
^multishot k) (+ (resume k 10) (resume k 20)))` hands each shot an env of its
own and prints `36`. `mk-before` builds it before the perform and returns it
after, so both shots are handed the one env: the case where a caller that
freed its result would free it twice. Under ASan the fixture has no memory
error.

## Left over

- The fixture leaks every env it is handed (488 bytes in 18 allocations),
  single-shot handlers included, by the rule the last
  fix direction above describes: `fn_tail_may_suspend` keeps a function that
  performs from being stamped `returns_fresh_closure`, so its caller does
  not free the result. Freeing it when the handler is known to be one-shot
  belongs with
  [closure-sum-field-handed-out-leaks](../reported/closure-sum-field-handed-out-leaks.md).
- A curried result, `(fn [int] (fn [int] int))`, since admitted:
  [cps-performing-fn-returning-curried-fn-refused](cps-performing-fn-returning-curried-fn-refused.md).

