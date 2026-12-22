# A performing function that returns a function value is refused

**Severity: low (false refusal, compile error).** Flag-independent, compiled
path; `tur --interpret` runs it. Filed 2026-12-13, looking for a fixture for
[closure-sum-field-handed-out-leaks](closure-sum-field-handed-out-leaks.md)'s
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

`fn_sig_ok` (`src/compiler/emit_cps_ir.c:3998`) admits three kinds of result:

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
