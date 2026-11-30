# `(async f)` on a `^fat` function parameter jumps into the closure box

**Status: RESOLVED 2026-11-29** (found and fixed the same day) -- see
[Resolution](#resolution).

**Severity: high (SIGSEGV, no diagnostic).**

Found 2026-11-29 while testing
[async-capturing-body-env-never-freed](../reported/async-capturing-body-env-never-freed.md)'s
function-parameter shape.

## Repro

```turmeric
(defn run-fat [^fat f : (fn [] int)] : int (await (async f)))
(defn main [] : nil
  (let [k 5]
    (println (run-fat (fn [] : int (+ k 1))))))   ; 6 -- SIGSEGV instead
```

```
ERROR: AddressSanitizer: SEGV on unknown address 0x503000000048
Hint: PC is at a non-executable region. Maybe a wild jump?
```

## Root cause

The spawn's emitter (`EX_ASYNC`, `src/compiler/emit_expr.c`) picks between a
bare function pointer (`tur_async_fiber`) and a fat box (`tur_async_fiber_closure`,
which reads the thunk out of slot 0 and calls it with the box) from the
spawned expression's type: `type.as.fn.boxed`. A `^fat` parameter is a fat
box, but its fn type does not carry `boxed` -- the binding does (`is_fat`). So
the emitter wrote `tur_async_fiber((int64_t(*)(void))(intptr_t)f)`, and the
fiber called the box's address as code.

A plain `(fn [] T)` parameter never reached this: it is a rank-2 poly fn value
that `elab_async` wraps in a thunk (`async-of-fn-param`).

## Resolution

The emitter reads `is_fat` off a spawned variable's binding and treats it as
boxed everywhere it asked the type (`fn_boxed`). Pinned by `fat` in
`tests/fixtures/async-fn-param-spawn-awaited` (leak-checked).
