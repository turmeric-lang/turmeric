# A fn-typed global initialised from a block that yields a capturing lambda crashed when called

**Severity: high (a segfault at the first call, no diagnostic).** Found
2026-12-01 while checking owned-containers-plan P6's R1 for a place's
initial value. Independent of `--enable=owned-containers`. **RESOLVED
2026-12-03** (see Fix, below).

## Repro

```turmeric
(def ^mut g : (fn [int] int) (let [k 4] (fn [x : int] : int (+ x k))))
(defn main [] : int
  (println (g 1))
  0)
```

`tur run` exits 139. The same with an immutable `(def g : (fn [int] int) ...)`.
Each of these works and prints 5:

- no type annotation: `(def ^mut g (let [k 4] (fn ...)))`;
- a lambda that captures nothing: `(let [k 4] (fn [x : int] : int (+ x 4)))`;
- the lambda written directly as the initial value.

## Root cause

The global's initial value is boxed into a fat handle a second time. The
`let` yields the capturing closure's own fat handle (an env whose first field
is the code pointer, behind a drop-glue header), and the def then wraps that
handle as if it were a bare function, in a header-0 box whose shim is
`__tur_fatshim1`:

```c
__t206[0] = (int64_t)(intptr_t)__tur_fatshim1;
__t206[1] = (int64_t)(intptr_t)__t202;   /* already a fat handle */
g_10 = __t206;
```

The call then jumps through the env as code. The block's type is the
annotation's `(fn [int] int)` without `boxed`, so the conversion to the
global's fat cell (`elab_fn_value_to_fat` or the def's own init path in
`elab_def`, src/compiler/elab_fns.c) takes it for a thin function value.

## Fix directions

- Carry `boxed` through a block's type when its value is a capturing
  closure (the `let`, `do` and `if` yielding one), so the def stores it as
  is.
- Or have the def's conversion look through the block to the lambda it
  yields, as the unannotated path already ends up doing.

## Fix

The block's type was not the problem: the `let`, an `if` over one, and a
call of a function that returns a capturing closure are all typed `boxed`
already. The def's annotation dropped it -- `elab_def` (src/compiler/elab_fns.c)
wraps the value in an `EX_ASCRIBE` of the declared type, the thin
`(fn [int] int)` -- and everything downstream read the ascription: a `^mut`
global passed it to `elab_fn_value_to_fat` as a thin value (the second box),
and an immutable one was called as a bare code pointer. The same crash
followed `(def g : (fn [int] int) (mk 3))` with `mk` returning a capturing
closure, immutable or not, found 2026-12-03 probing owned-containers-plan P7.

The ascription now keeps `boxed` when the value under it is already a fat
handle (not for a `cfnptr` annotation). Pinned by
`tests/fixtures/fn-global-closure-init-boxed` (a call, a `let` and an `if`,
`^mut` and not; both engines).
