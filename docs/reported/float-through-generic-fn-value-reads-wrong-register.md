# A float through a generic function value is read from the wrong register

**Severity: medium-high (silent wrong answer, no diagnostic).** Compiled
path and `tur jit`; `tur --interpret` prints the right values. Found
2026-12-25 beside
[curried-fn-param-with-tyvar-result-called-thin](../archive/curried-fn-param-with-tyvar-result-called-thin.md),
and on `main` before it. Every repro is right at `int` and at `cstr`: a
word and a float differ only in which register carries them.

**Shape 1 is FIXED (2026-12-25); shapes 2 and 3 are open.**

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

## 2. A generic's nested closures are not cloned for a float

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

## 3. One instantiation is handed both conventions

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

## Fix directions

- **1**: done, above.
- **2**: clone the closures nested inside a returned closure with it, or
  keep the whole chain erased and have the caller read words (the declared
  result of the head is still `A` there, which is what
  `float_bits_back` in `emit_expr.c` keys on for one level).
- **3**: adapt at the boundary. The call site of `gapp-v` sees the
  argument's own type: a concrete `(fn [int] (fn [float] float))` yields
  typed inner closures, a generic one with an unbound variable yields erased
  ones. The one-level adapters exist (`word_params`, `erased_result` on
  `EX_FN_TO_FAT`); a function-typed RESULT inside the argument has none.
