# A curried function bound from a `handle` is called as a bare function pointer

> Status: resolved 2026-12-25. The `handle` was one of many routes to the
> same crash; see *Wider than the `handle`* and *Fix* below.

**Severity: medium (segfault at run time, no diagnostic).** Compiled path;
`tur --interpret` prints `6`. Filed 2026-12-25, found probing
[cps-performing-fn-returning-fn-value-refused](cps-performing-fn-returning-fn-value-refused.md);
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
([cps-performing-fn-returning-curried-fn-refused](cps-performing-fn-returning-curried-fn-refused.md),
resolved by the same change).

## First reading (2026-12-25, superseded below)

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

## Wider than the `handle` (measured 2026-12-25)

Every one of these segfaulted on `main` too, with `curried` as above and
`other` a second function of the same type:

- a join of two producers:
  `(let [f (if c (curried 1) (other 1)) g (f 2)] (g 3))`, and the same with
  `match` or `cond`;
- a parameter:
  `(defn app [f : (fn [int] (fn [int] int)) x : int] : int ((f x) 3))` called
  as `(app (curried 1) 2)`;
- a struct field, a sum payload, a `(Vec (fn [int] (fn [int] int)))` element
  or an `Option` payload of that type, read back and called twice;
- a module-level `(def held (curried 1))`, and a `^mut` local a `set!`
  retargets;
- a type variable instantiated at the function:
  `(defn gapp [A] [f : (fn [int] A) x : int] : A (f x))` with
  `(gapp curried 1)`;
- three levels, `(fn [int] (fn [int] (fn [int] int)))`, and
  `(fn [float] (fn [float] float))`;
- a producer whose tail is another producer's value: a self-recursive one, or
  an `if` of `(curried 1)` and a lambda.

The only shapes that worked were those where the elaborator could follow the
value back to the one lambda that made it (`closure_fn_binding`,
`expr_closure_fn_binding` in `src/compiler/elab_core.c`): a `let` of the call,
a `do` or inner `let` around it, an `if` whose two arms are the same producer.
That is why the `do` and `if` forms listed above printed `6`.

## Root cause

A function whose declared result is a function type returns a fat handle,
always, and its result type is marked `boxed` to say so ("fn-value fat
normalization stage 2", `src/compiler/elab_fns.c`). Four places exempted a
result that is itself a function-returning function (`result_kind == TY_FN`):
the pre-mark for a self-recursive defn, the two stage-2 passes (defn and
lambda), and the two markings for a body that yields a capturing closure. The
comment gave the reason: such a result already lowers to `int64_t`, so its C
spelling needed no fix.

The exemption left the TYPE silent on what the value is. `curried` returned a
closure handle typed as a non-`boxed` `TY_FN`, and every consumer without a
`closure_fn_binding` read that as a bare code pointer:

- a call through it cast the handle to a function pointer (the repro);
- a call site handing it to a fn-typed parameter wrapped it in a
  `__tur_fatshim1` box, as it does a bare function, so the callee's fat
  dispatch then called the handle as code.

The function-type annotation had the matching gap one level down. Only the
parameter pass marked the results NESTED in an annotation as fat handles
(`elab_fns.c`, "a NESTED concrete effect-free fn RESULT"); a struct field's,
a sum payload's, a type argument's and a declared result's annotation left
them thin, so `((f 1) 2)` called `(f 1)` thin wherever `f` was read from one
of those.

## Fix (2026-12-25)

- The four exemptions are gone (`src/compiler/elab_fns.c`): a curried result
  is tail-normalized and marked `boxed` like any other function result. Its C
  spelling moves from `int64_t` to `void *`, in the definition, the forward
  declaration and the callers together.
- `type_expr_from_form` (`src/compiler/elab_types.c`) marks a function type's
  function-typed result `boxed` when it resolves the annotation, for both the
  `(fn [..] R)` and the `(-> .. R)` spelling. A `c-fn` and a result with a
  type variable in its signature are left as they were
  (`fn_result_type_is_fat_normalized`).
- `fn_type_mark_nested_results_boxed` (`src/compiler/types.c`) does the same
  for a result type that did not come from an annotation, at the five places
  a declared result is marked, and for a struct field's type
  (`src/compiler/elab_structs.c`).

Every shape listed above prints what `tur --interpret` and `tur jit` print.
Generated C changed for 5 of the 5,384 existing fixtures; each prints the
same output with the same leak total or a smaller one, and no ASan or UBSan
error.

One compile error went with it. `(defn named [] : (fn [int] (fn [int] int))
adder)`, a producer whose tail is a NAMED function that returns a closure,
was recorded as returning that closure (`returns_closure_fn_binding`), one
level off: `((named) 1)` was typed `int` and `(((named) 1) 41)` failed with
"expression in call head has type `int`, which is not callable", on both
engines. `fn_body_closure_fn_binding` (`elab_fns.c`) no longer reads a
closure off such a tail.

Fixtures: `tests/fixtures/curried-fn-value-without-its-producer` (27 lines,
both engines) and `cps-performing-fn-returns-curried-fn`.

## Left over

- A curried PARAMETER whose inner result has a type variable,
  `[f : (fn [int] (fn [int] A))]`, called `(f 1)` thin. Fixed the same day:
  [curried-fn-param-with-tyvar-result-called-thin](curried-fn-param-with-tyvar-result-called-thin.md).
- The closures a chained call makes are leaked, before and after:
  [curried-call-chain-intermediate-closures-leak](../reported/curried-call-chain-intermediate-closures-leak.md).

