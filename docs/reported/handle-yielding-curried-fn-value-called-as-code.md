# A curried function bound from a `handle` is called as a bare function pointer

**Severity: medium (segfault at run time, no diagnostic).** Compiled path;
`tur --interpret` prints `6`. Filed 2026-12-25, found probing
[cps-performing-fn-returning-fn-value-refused](../archive/cps-performing-fn-returning-fn-value-refused.md);
it is on `main` without that change.

## Repro

```turmeric
(defeffect Ask [] : int)
(defn curried [k : int] : (fn [int] (fn [int] int))
  (fn [a : int] : (fn [int] int)
    (fn [b : int] : int (+ a b k))))
(defn main [] : int
  (let [f (handle (curried 1) (Ask [] k) (resume k 10))
        g (f 2)]
    (println (g 3)))
  0)
```

`tur build` succeeds, with a TUR-W0033 warning that the `Ask` clause is
unreachable, and the program dies with SIGSEGV. Under ASan the faulting pc is
a heap address: the env of the lambda, entered as code.

Shapes that print `6`:

- no `handle`: `(let [f (curried 1) g (f 2)] ..)`;
- the call under a `do`, an `if` or an inner `let` in the `handle`'s place;
- a result that is not curried:
  `(defn two [k : int] : (fn [int int] int) ..)` bound from the same `handle`.

When the body does perform (`(handle (curried (perform (Ask))) ..)`), the
program is refused at compile time instead
([cps-performing-fn-returning-curried-fn-refused](cps-performing-fn-returning-curried-fn-refused.md)).

## Root cause

Not run to ground. The emitted `main` shows the symptom:

```c
int64_t __ps_210 = (curried(INT64_C(1)));
int64_t f = (int64_t)(intptr_t)(__ps_210);
tur_fnptr_int64_t_int64_t_t __ps_211 =
    (((tur_fnptr_int64_t_int64_t_t (*)(int64_t))(intptr_t)f)(INT64_C(2)));
```

`f` holds the fat closure `curried` returned, and the call casts the handle
itself to a function pointer. Without the `handle`, `(f 2)` goes through the
fat protocol (the thunk in slot 0, the env as its first argument). The
`handle` is dropped, its clause being unreachable, and what is left gives `f`
the `handle` expression's type: a curried `TY_FN`, which is not marked
`boxed` (a non-curried function-value result is, which is why `two` works),
with no record that the value came from a call that returns a closure.

## Fix directions

- Where a `handle` with no reachable clause is reduced to its body, give the
  result the body's own expression (or its closure provenance), so the `let`
  sees `(curried 1)` as it does without the `handle`.
- Or mark a curried function type `boxed`, as a defn's declared
  function-value result already is; the call then takes the fat protocol
  whatever expression produced the value. The same change is one of the fix
  directions of the report linked above.
