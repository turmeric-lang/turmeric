# A performing function that returns a curried function is refused

> Status: resolved 2026-12-25, by the second fix direction below.

**Severity: low (false refusal, compile error).** Compiled path;
`tur --interpret` runs it. Filed 2026-12-25, left over from
[cps-performing-fn-returning-fn-value-refused](cps-performing-fn-returning-fn-value-refused.md),
which admitted every other function-value result.

## Repro

```turmeric
(defeffect Ask [] : int)
(defn curried [k : int] : (fn [int] (fn [int] int))
  (let [n (perform (Ask))]
    (fn [a : int] : (fn [int] int)
      (fn [b : int] : int (+ a b k n)))))
(defn main [] : int
  (println
    (handle (((curried 1) 2) 3)
      (Ask [] k) (resume k 10)))   ; 16
  0)
```

`tur build` fails with `error: this effect operation has no lowering here` at
the `perform`. `TUR_TRACE_EVICT=1` prints `[EVICT] SIG-REJECT eff=1 curried`.
The definition alone is enough: the error is reported with no call of
`curried` in the program.

## Root cause

A function whose result is itself a function is carried as an `int64_t`
handle in C, not `void *` (`type_c_name`, `src/compiler/types.c`, the
"closure-returning-instance-method" case), and its type is not marked
`boxed`. Two gates read that bit:

- `fn_value_ret` (`src/compiler/emit_cps_ir.c`), the result gate the archived
  report added, admits a `boxed` result only, so that it agrees with the
  forward declaration's `void *`.
- `slot_ok_t`, same file, carries a function value across a DK slot only when
  its type is `boxed`. With the result gate widened to any closure type (tried
  2026-12-25), `curried` was admitted and its caller was evicted instead:
  `TUR_TRACE_CORE=1` printed `[CORE-FAIL] kind=9`, the `CT_HANDLE` whose value
  is the curried function, and the same for a `let` that binds it.

## Fix directions

- Admit the int64 carrier in both gates: a non-`boxed`, non-`cfnptr` `TY_FN`
  whose C name is `int64_t` crosses as the word it already is. The entry
  wrapper then returns `int64_t`, which is what `binder_ctype_full` spells.
- Or mark a curried function type `boxed` where a defn's declared result is
  (`fn-typed-tyvar-drops-a-capturing-closure` did that for a lambda's), which
  moves its C spelling to `void *` everywhere and makes both gates agree
  unchanged. That is the wider change: it moves every curried function's
  signature.

Check the result against
[handle-yielding-curried-fn-value-called-as-code](handle-yielding-curried-fn-value-called-as-code.md),
which is the same type reaching a caller that does not know it is a closure.

## Fix (2026-12-25)

The second direction, made for
[handle-yielding-curried-fn-value-called-as-code](handle-yielding-curried-fn-value-called-as-code.md):
a curried function result is marked `boxed` like every other function result,
so its C spelling is `void *` and `fn_value_ret` and `slot_ok_t` admit it with
no change of their own. The repro prints `16`.

`tests/fixtures/cps-performing-fn-returns-curried-fn` has it called in a
chain, bound from a `handle`, handed to a curried parameter, with the
`perform` before and after the closure is built, and under a `^multishot`
handler that resumes twice; every line equals `tur --interpret` and
`tur jit`. The closures are leaked, as every closure a performing function
returns is
([cps-performing-fn-returning-fn-value-refused](cps-performing-fn-returning-fn-value-refused.md),
*Left over*).

