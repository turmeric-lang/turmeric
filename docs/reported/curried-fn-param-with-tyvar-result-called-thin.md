# A curried parameter whose inner result has a type variable calls that result as a bare function pointer

**Severity: medium (segfault at run time, no diagnostic).** Compiled path and
`tur jit`; `tur --interpret` prints `4`. Filed 2026-12-25, left over from
[handle-yielding-curried-fn-value-called-as-code](../archive/handle-yielding-curried-fn-value-called-as-code.md),
and on `main` before it.

## Repro

```turmeric
(defn curried [k : int] : (fn [int] (fn [int] int))
  (fn [a : int] : (fn [int] int)
    (fn [b : int] : int (+ a b k))))
(defn gapp2 [A] [f : (fn [int] (fn [int] A))] : A ((f 1) 2))
(defn main [] : int
  (println (gapp2 (curried 1)))   ; 4
  0)
```

`tur build` succeeds and the program dies with SIGSEGV. The same with the
inner call bound first, `(let [g (f 1)] (g 2))`, and with a generic producer
as the argument, `(defn konst2 [A] [x : A] : (fn [int] (fn [int] A)) ..)`.

These print the right answer:

- the same parameter with a concrete inner result,
  `[f : (fn [int] (fn [int] int))]`;
- a type variable for the whole inner function,
  `(defn gapp [A] [f : (fn [int] A) x : int] : A (f x))` with
  `((gapp curried 1) 2)`;
- a chain on the generic producer with no parameter between,
  `(((konst2 7) 1) 2)`.

## Root cause

The emitted `gapp2` shows it:

```c
int64_t __ps_211 = ((*( tur_thunk_int64_t_int64_t_t *)((void *)(intptr_t)(f)))
                        ((void *)(intptr_t)(f), INT64_C(1)));
int64_t (*__call_head_19)(int64_t) = (int64_t (*)(int64_t))(intptr_t)(__ps_211);
int64_t __ps_212 = (((int64_t (*)(int64_t))(intptr_t)__call_head_19)(INT64_C(2)));
```

`(f 1)` is dispatched through the fat protocol, and its result -- the closure
handle `curried`'s lambda returned -- is called as a code pointer.

A function-typed result nested in an annotation is marked `boxed` only when
`fn_result_type_is_fat_normalized` holds (`src/compiler/types.c`), and that
predicate refuses a signature with a named type variable. Its comment gives
the reason: a type-variable function type is a fat handle in PARAMETER
position but not as a declared RESULT, because the stage-2 tail normalizer
would double-box against the poly-call protocol, which boxes a returned
closure itself. So `(fn [int] A)` here stays unmarked, and nothing else says
the value is a handle.

A producer with such a result is not normalized either, so the value really
can be thin: `(fn [a : int] : (fn [A] A) (fn [x : A] : A x))` returns a
captureless lambda's code pointer. The type cannot say which it is.

## Fix directions

- Normalize a type-variable function RESULT as the parameter position already
  is: the producer boxes its tail leaves, the annotation marks the nested
  result. The double-boxing the comment warns about has to be settled first,
  at the poly call that boxes the returned closure.
- Short of that, refuse the call: a `(f 1)` whose result type is a function
  with a type variable and no `boxed` mark, called again, could be a compile
  error that names the workaround (a concrete inner result, or a type
  variable for the whole inner function).
