# A float through a generic function value is read from the wrong register

> **Status: RESOLVED 2026-12-25.** All three shapes are fixed; see the
> "Fixed" note under each. One narrower case is left and has its own
> report:
> [generic-fn-result-only-tyvar-built-erased-at-float](../reported/generic-fn-result-only-tyvar-built-erased-at-float.md).

**Severity: medium-high (silent wrong answer, no diagnostic).** Compiled
path and `tur jit`; `tur --interpret` prints the right values. Found
2026-12-25 beside
[curried-fn-param-with-tyvar-result-called-thin](curried-fn-param-with-tyvar-result-called-thin.md),
and on `main` before it. Every repro is right at `int` and at `cstr`: a
word and a float differ only in which register carries them.

Three shapes, three mechanisms. They share one cause: the code that builds a
closure and the code that calls it each pick "typed" (`double` in xmm0) or
"erased" (the bits in a general register) from what they can see, and nothing
makes them agree.

## 1. A generic call in argument position uses the base function -- FIXED

> **Fixed 2026-12-25.** The pass that registers a call for its
> per-instantiation clone (`emit_abi_scan_expr`,
> `src/compiler/emit_module.c`) had no case for the nodes that box a
> function value for a fn-typed slot (`EX_FN_TO_FAT`, `EX_POLY_TO_FAT`,
> `EX_POLY_WRAP`) nor for a variadic call's surplus arguments
> (`EX_CONS_LIST`), so a call under one was never registered and went to
> the base function. It descends into all four now. Pinned by
> `tests/fixtures/float-generic-fn-value-as-argument/`; no existing
> fixture's emitted C changed.

```turmeric
(defn half [b : float] : float (/ b 2.0))
(defn twice [A] [f : (fn [A] A)] : (fn [A] A)
  (fn [x : A] : A (f (f x))))
(defn app1 [A B] [f : (fn [A] B) x : A] : B (f x))
(defn main [] : int
  (println ((twice half) 5.0))        ; 1.25
  (println (app1 half 5.0))           ; 2.5
  (println (app1 (twice half) 5.0))   ; prints 0, should be 1.25
  0)
```

The first line calls `twice`'s float instantiation, whose closure takes and
returns `double`. The third calls the BASE `twice` and hands its closure to
`app1`'s float instantiation:

```c
void * __ps_215 = (twice((int64_t)(intptr_t)(__t214)));
double __ps_216 = (app1__spec__double_int64_t_double(
                       (int64_t)(intptr_t)(__ps_215), 5.0));
```

The base closure reads its argument as a word and returns a word; `app1`'s
instantiation calls it through `tur_thunk_double_double_t`. `(app1 (compose
half half) 9.0)` prints 0 the same way.

## 2. A generic's nested closures are not cloned for a float -- FIXED

> **Fixed 2026-12-25.** `emit_inner_closure_needs_float_spec` asks about
> the closure a returned closure RETURNS, to any depth, and
> `emit_abi_link_returned_closure_chain` (`src/compiler/emit_module.c`)
> clones each level under the outer instantiation's bindings and links it to
> the clone that builds it. `(let [k (konst2 7.25) j (k 1)] (j 2))` is
> right too: the value is typed whoever calls it.

```turmeric
(defn konst2 [A] [x : A] : (fn [int] (fn [int] A))
  (fn [a : int] : (fn [int] A)
    (fn [b : int] : A x)))
(defn main [] : int
  (println (((konst2 7) 1) 2))      ; 7
  (println (((konst2 7.25) 1) 2))   ; prints 4.6e-310, should be 7.25
  0)
```

`konst2__spec__void___double` stores `x` as its bits in the base env and
installs the base thunks. The inner one returns those bits in a general
register, and the caller, which knows the instantiated type, calls it
through `tur_thunk_double_int64_t_t`. A returned closure is cloned per
instantiation at one level (`inner_float`, `emit_abi_register_call`,
`src/compiler/emit_module.c`); the closure that closure returns is not.
`(((ret-ret 5.5)))` with `ret-ret [A] [x : A] : (fn [] (fn [] A))` is the
same.

## 3. One instantiation is handed both conventions -- FIXED

> **Fixed 2026-12-25**, with shape 2: they were one decision. Once every
> level of a generic's returned closure is built at the instantiation, a
> clone has one convention to call with. Inside a clone, a function value
> whose declared result RESOLVES to a float is called with a `double`
> result (`src/compiler/emit_expr.c`, beside `float_bits_back`), where it
> used to pass `double` and read a word. Fixing shape 2 alone made
> `(gapp2 (konst2 7.25))` wrong, which is why they landed together.
>
> `(gapp-v ident2 4.5)` prints 4.5 now, but by the register it leaves
> alone, not by construction: `ident2`'s lambda is still built erased.
> That is the case left open.

```turmeric
(defn curried-f [k : float] : (fn [int] (fn [float] float))
  (fn [a : int] : (fn [float] float)
    (fn [b : float] : float (+ b k))))
(defn ident2 [A] [a : int] : (fn [A] A)
  (fn [x : A] : A x))
(defn gapp-v [A] [f : (fn [int] (fn [A] A)) v : A] : A ((f 1) v))
(defn main [] : int
  (println (gapp-v ident2 4))                ; 4
  (println (gapp-v ident2 4.5))              ; 1.2e-322, should be 4.5
  (println (gapp-v (curried-f 1.5) 2.25))    ; 4.7e-310, should be 3.75
  0)
```

`gapp-v`'s float instantiation calls the inner function with its parameter
cast at `double` and its result read as a word:

```c
int64_t __ps_250 = ((*( tur_thunk_int64_t_double_t *)(...))(..., v));
```

`curried-f`'s inner closure is written at concrete types: it takes `double`
and returns `double`, so the parameter is right and the result is not.
`ident2`'s inner lambda was built with `A` unknown (no argument of `ident2`
binds it): it takes a word and returns a word, so the result is right and
the parameter is not. The same body cannot be right for both.

The comment at the result cast (`src/compiler/emit_expr.c`, the
"fnsan-parametric-fn-field-read-by-spec" block) records the choice: a float
result is left as a word because "a box built erased returns its bits".

## A lambda that captures nothing (found by the Windows JIT job)

The first version of the shape 2 fix passed everywhere but Windows, where
`(gapp-v (mk-id 0.5) 9.75)` printed 0. `mk-id`'s lambdas capture nothing,
so they are lifted to globals and the closure-clone path never saw them:
the innermost was still the base, taking and returning words, under a box
spelled `double (double)`. It printed 9.75 on Linux and macOS only because
it is an IDENTITY: the caller put the float in xmm0 and read xmm0 back.
Windows passes the second argument in xmm1 whatever the first is.

A lambda returning the SECOND of two parameters shows it on every host, and
showed more: `(defn mk [A] [x : A] : (fn [A A] A) (fn [y : A z : A] : A
z))` with `((mk 0.5) 1.5 2.5)` printed 1.5 -- right on `main`, broken by
the type-variable-result change in the same PR, which boxed the base lambda
behind a typed entry. Three changes:

- `emit_abi_scan_expr` clones a lifted lambda under the active bindings
  where a clone boxes it (the `EX_FN_TO_FAT` case), and
  `emit_abi_scan_one_fn_value` clones one whose own signature is unchanged
  but which RETURNS a function over a float-bound variable, linking a
  capturing lambda it returns.
- A function result's box in a clone is checked against the boxed
  function's RECORDED signature, as an argument's box already was
  (`src/compiler/emit_expr.c`, the sink-aware block): a named generic
  returned from a generic (`(defn mk-gid [A] [x : A] : (fn [A] A) gid)`)
  is the base `gid`, and gets a converting adapter.
- A function-typed slot whose result is itself a function reads that
  result as a handle, never the erased word (`fn_sink_result_is_handle`),
  and a pointer result from a callee whose declared result is still a type
  variable is read as the word it is.

The whole corpus runs clean under `tests/run-fnsan.sh` with these. What it
still finds, at `cstr`, predates this work:
[generic-returned-closure-at-cstr-not-type-exact](../reported/generic-returned-closure-at-cstr-not-type-exact.md).

**Probe with two float parameters and return the second.** An identity, or
any one-parameter function, cannot show a signature mismatch on a host that
passes words and floats in separate register sequences.

## What pins it

`tests/fixtures/float-generic-fn-value-as-argument/` (shape 1) and
`tests/fixtures/float-generic-nested-closure/` (shapes 2 and 3, with
second-of-two lambdas at every depth and capture pattern). Compiled with gcc
and clang, the JIT and the interpreter agree on both, and both are clean
under `-fsanitize=function`. `bash tests/run.sh` passes with no snapshot
moved.
