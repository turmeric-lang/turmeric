# A `defer` that reads a pass-by-pointer parameter reads garbage

> **Status: fixed 2026-12-17.** The defer's env copies the parameter's
> value (`.p = *p`), not the pointer it arrives as. See
> [Resolution](#resolution).

**Severity:** high (a wrong answer, with or without any flag, in a program
the compiler accepts; `cc` only warns).

A by-value aggregate parameter -- a struct wider than the register
threshold, or a by-value sum -- arrives in the emitted C as a `const T *`
(`ctx->pbp_param_ptrs`), and every read of it dereferences that pointer. A
`defer` copies the names its body reads into a stack env when the defer is
pushed. That copy wrote the parameter's name as is, so the env's `T` field
was set from a `const T *`. `cc` reported `-Wint-conversion` (or an
incompatible-pointer warning) and built it, and the deferred body read the
pointer's bits as the value.

Found 2026-12-17 while probing a `defer` after an owned parameter's
`match` for
[sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md).
The build before the fix printed those values with no flag set.

## Repro

```turmeric
(defstruct P [a : int b : int c : int d : int e : int])
(defdata E (Two int int) (No))

(defn size [e : E] : int
  (match e
    (Two a b) (+ a b)
    (No)      0))

(defn wide [p : P] : int
  (do (defer (println (.a p)))
      (.b p)))

(defn sum [e : E] : int
  (do (defer (println (size e)))
      1))

(defn main [] : int
  (println (wide (P 7 8 9 10 11)))
  (println (sum (Two 3 4)))
  0)
```

`tur --interpret` prints `7 8 7 1`. The compiled program printed a stack
address for the first line and `0` for the third.

## Resolution

The defer env initializer (`src/compiler/emit_expr.c`, the
`__defer_env_N` fill) writes `.field = *name` for a capture that is one of
the function's pass-by-pointer parameters, as every other read of such a
parameter does. Fixture `defer-captures-pass-by-pointer-param`.
