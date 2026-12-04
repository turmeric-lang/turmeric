# `(vec-of f)` over a function parameter leaks a 32-byte box per call

**Severity: low (a small per-call leak in ordinary code).**
Flag-independent and compiled only; the interpreter does not box. With
`--enable=owned-containers` the vector is freed, so this box is the only
leak left. Found 2026-12-04 while probing owned-containers-plan P5 with an
event bus whose handler lists are built with `vec-of`.
**RESOLVED 2026-12-04** (see Fix, below).

A `(fn ...)` parameter is a carrier pointer (`ptr<void>`). When it reaches a
type-variable slot, the argument check boxes it into a fat handle
(EX_POLY_TO_FAT, heap-allocated). `vec-of` binds its first element and
hands it twice:

- to `(vec-empty-like__ __vw)`, whose `^borrow witness : A` only types the
  result;
- to `(vec-push! __v __vw)`.

The push's box goes into the vector, which owns it. The witness's box goes
to a callee that neither keeps nor frees it, so nothing ever frees it.

## Repro

```turmeric
(defn one [f : (fn [int] int)] : int
  (let [hs (vec-of f)]
    ((vec-get hs 0) 5)))

(defn main [] : int
  (let [k 10]
    (println (one (fn [x : int] : int (+ x k))))
    (println (one (fn [x : int] : int (* x 2)))))
  0)
```

Compiled under ASan with `--enable=owned-containers`, this reported
`Direct leak of 64 byte(s) in 2 object(s)`, allocated in `one`.

## Root cause

The fn-parameter-at-type-variable-slot box in `elab_call.c` (the
`is_poly_fn` carrier case of the argument loop) always heap-allocated its
EX_POLY_TO_FAT. A `^fat` sink a few lines further on already
stack-allocates its box (`stack_ok`) when the callee does not retain the
slot. This case did not.

## Fix

The box is stack-allocated (`stack_ok`) when the callee's slot is
non-retaining (`nonretain_param_mask` / `nonretain_box_param_mask`) or
declared `^borrow` (FA_BORROW). The box then lives in the call's frame,
and is gone when the call returns, which is when the callee is done with
it.

Fixture `owned-open-local-at-concrete-param` (leak-checked,
`--enable=owned-containers`): an event bus whose handler lists are built
with `(vec-of f)`.
