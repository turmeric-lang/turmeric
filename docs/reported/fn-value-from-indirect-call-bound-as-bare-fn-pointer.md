# fn-value-from-indirect-call-bound-as-bare-fn-pointer

Severity: medium (segfault at run time, no diagnostic; compiled path, no
flags). A `let` bound to the result of an INDIRECT call that returns a
function value is emitted as a bare C function pointer and called as one,
but the value is a closure handle. Calling it jumps into the heap.

Filed 2026-12-18, found while writing probes for the owned-sig spike
(`docs/upcoming/owned-signatures-spike-plan.md`); it reproduces with no
`--enable` flag at all, so it is not that work's.

## Repro

```turmeric
(defn mk [] : (fn [] (fn [] int))
  (let [k 3]
    (fn [] : (fn [] int) (fn [] : int (+ k 1)))))
(defn main [] : int
  (let [hs (:: (vec-new) (Vec (fn [] (fn [] int))))]
    (vec-push! hs (mk))
    (let [outer (vec-get hs 0)
          inner (outer)]
      (println (inner))))
  0)
```

`tur build` succeeds; the program dies with SIGSEGV (ASan: `SEGV on unknown
address`, the pc is a heap address). Expected output: `4`.

The same program with `outer` bound straight to `(mk)` -- no vector -- prints
`4`, and so does `((vec-get hs 0))` replaced by a direct call. What matters is
that `(outer)` is a call through a function VALUE whose own type returns a
function.

## Root cause (from the emitted C)

Working shape, `(let [outer (mk) inner (outer)] ...)`:

```c
void * __ps_212 = (__fn_10((void *)(intptr_t)(outer)));
int64_t inner_16 = (int64_t)(intptr_t)(__ps_212);
... (*( tur_thunk_int64_t_t *)((void *)(intptr_t)(inner_16)))((void *)(intptr_t)(inner_16)) ...
```

Crashing shape, `outer` read out of the vector:

```c
int64_t __ps_215 = ((*( tur_thunk_int64_t_t *)((void *)(intptr_t)(outer_16)))((void *)(intptr_t)(outer_16)));
int64_t (*inner)() = (int64_t (*)())(intptr_t)(__ps_215);
int64_t __ps_216 = (((int64_t (*)(void))(intptr_t)inner)());
```

The call of `outer_16` is right (through its thunk, with its env). Its
result is a closure handle, but the binding `inner` is declared `int64_t
(*inner)()` and called with no env: the handle's address is used as code.
So the `let` binding's representation is decided as "plain function" when
the init is an indirect call, where the direct-call path marks it a closure
handle.

## Fix directions

- Where a `let` binding's fn representation is chosen (emit_expr.c, the
  let-binding emission that prints `int64_t (*name)()`), an init that is a
  call through a function value must give the same answer as a direct call
  to a function whose declared result is a `(fn ...)`: a closure handle.
- A fixture with the repro above (and the direct twin) pins both.
