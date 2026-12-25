# A curried parameter whose inner result has a type variable calls that result as a bare function pointer

**Status: RESOLVED 2026-12-25** -- see "Fix" at the end.

**Severity: medium (segfault at run time, no diagnostic).** Compiled path and
`tur jit`; `tur --interpret` prints `4`. Filed 2026-12-25, left over from
[handle-yielding-curried-fn-value-called-as-code](handle-yielding-curried-fn-value-called-as-code.md),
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

## Tried 2026-12-25: normalize a type-variable result too

With `fn_result_type_is_fat_normalized` answering as the parameter predicate
does (no type-variable exclusion), the repro and every probe around it print
what the interpreter prints: `gapp2` on `(curried 1)` and on a generic
`konst2`, the `let`-bound form, three chained calls on the generic producer.
`bash tests/run.sh` then passes 5,291 of 5,292, and the one failure is the
obstacle:

- `generic-returned-lambda-heap-app`. `(defn mk-f [A] [x : A] : (fn [A] (Box
  A)) (fn [y : A] : (Box A) ..))` returns a captureless lambda, which the
  tail normalizer now wraps in a fat shim (`EX_FN_TO_FAT`). The per-spec
  clone of that lambda is found only when the body IS the lifted lambda
  (`lifted_ret`, `emit_abi_register_call`, `src/compiler/emit_module.c`), so
  the shim called the base `__fn_N`: "base constructor 'ctor_Box_Box' of a
  parametric type has no definition".
- Letting that recognizer look through the shim finds the clone, and the
  float instantiation then prints `1.18576e-322` for `7.1`: the shim is the
  word shim (`__tur_fatshim1`), which hands the clone's `double` parameter
  the argument's bits.

So the change needs a shim typed per instantiation for a captureless lambda a
generic returns, or a clone that keeps the word ABI behind the shim. Neither
was attempted; the experiment was reverted.

## Fix directions

- Normalize a type-variable function RESULT as the parameter position already
  is: the producer boxes its tail leaves, the annotation marks the nested
  result. What stands in the way is measured above: the shim a generic's
  captureless returned lambda gets. No double-boxing showed in the suite.
- Short of that, refuse the call: a `(f 1)` whose result type is a function
  with a type variable and no `boxed` mark, called again, could be a compile
  error that names the workaround (a concrete inner result, or a type
  variable for the whole inner function).

## Fix (2026-12-25)

The first direction: `fn_result_type_is_fat_normalized`
(`src/compiler/types.c`) is the parameter rule now, type variables
included. A function-typed result is a closure handle whether or not its
signature names a type variable, at every level, from every producer.

The repro was the narrow end of it. These crashed on `main` too, with no
curried parameter in sight, because a generic that returns a function
PARAMETER returned the parameter's handle while its caller called a bare
pointer:

```turmeric
(defn same [A] [f : (fn [A] A)] : (fn [A] A) f)
((same inc) 1)                          ; segfault

(defn pick [A] [c : bool f : (fn [A] A) g : (fn [A] A)] : (fn [A] A)
  (if c f g))
((pick true inc (fn [x : int] : int (* x 10))) 4)   ; segfault
```

The two obstacles recorded under "Tried" above, and what cleared them:

- **The clone of a generic's captureless returned lambda.** The recognizer
  in `emit_abi_register_call` (`src/compiler/emit_module.c`, `lifted_ret`)
  looks through the bare-to-fat shim the tail normalizer puts round the
  lifted lambda's name.
- **The shim typed per instantiation.** The shim the normalizer builds
  carries the declared result as its `sink_fn_type`
  (`elab_normalize_fn_tail_leaves`, `src/compiler/elab_fns.c`). The emitter
  already resolves that type through the instantiation and spells the box's
  adapter to match, so `mk-f`'s float clone boxes
  `__fn_13__spec__..._double` behind an adapter taking `double`. With a
  type variable left in it, the generic word shim is that adapter.

One call site needed the mirror. `((ident2 1) 3.5)` with `ident2 [A] [a :
int] : (fn [A] A)` builds its lambda with `A` unknown, so the box takes and
returns words. The call cast its parameter that way and read the result as
`double` -- right on `main` only because the bare lambda left the argument
in the float register. The fat call reads the word and takes its bits when
the callee's declared result is still a type variable (`float_bits_back`,
`src/compiler/emit_expr.c`).

A generic's thin leaf takes the STATIC box (`static_ok`, `opaque_static`).
Its result reaches consumers that cannot tell a box made per call from a
parameter's handle handed back, so none of them would free one. The lines of
the fixture that already worked leak 6 allocations where they leaked 8.

`bash tests/run.sh` passes; one snapshot moved
(`generic-returned-lambda-heap-app`, whose output is unchanged). Pinned by
`tests/fixtures/generic-fn-result-is-a-handle/`: the curried-parameter
consumers over concrete and generic producers, and generics that return a
parameter, a join, a named generic, a captureless lambda and a capturing
one. Compiled (gcc and clang), JIT and interpreter agree.

**Not fixed, and not new.** A FLOAT through these shapes is still wrong in
several places where it was wrong or crashed before:
[float-through-generic-fn-value-reads-wrong-register](../reported/float-through-generic-fn-value-reads-wrong-register.md).
Two of its lines (`(gapp-v (curried-f 1.5) 2.25)` and `((gret (konst2 2.5))
10)`) segfaulted before this fix and print a wrong float after it.
