# A `return` in a `let` binding's value skipped the enclosing scopes' frees

> Status: RESOLVED 2026-12-18. Severity: low (leak, 16 to 32 bytes per call;
> never a use-after-free). No flag needed.

## Repro

```turmeric
(defstruct Pos [x : int y : int])

(defn f [c : int] : int
  (let [r (:: (Err (Pos c c)) (Result int Pos))]
    (let [x (if (> c 1) (return 7) 0)]
      (+ x (+ 100 (match r (Ok v) v (Err p) (. p x)))))))

(defn main [] : int
  (println (f 2))
  0)
```

Built with AddressSanitizer, `(f 2)` leaked 16 bytes: the box that holds
`r`'s `Pos`. `(f 1)`, which does not return early, freed it. Moving the
`(if ... (return 7) 0)` out of the binding and into the `let`'s body freed it
on both paths.

## Cause

`expr_contains_return_or_throw` (`src/compiler/emit_core.c`) answers "can
control leave this expression". For a `let` it read the body and not the
bindings' values. The outer `let` above therefore took the emitter's path for
a body that cannot leave: the box free was emitted once, at the end of the
scope, and was not put on the list every early exit runs first
(`any_scope_drops`). The inner `return` jumped past it.

## Fix

The `let` case reads each binding's value as well as the body. One function,
one loop.

## How it was found

By `--enable=owned-sig` (the ownership spike). That pass frees a function's
locals after its body's value is computed, which it writes as
`(let [v BODY] (do FREES v))`, so every early `return` in a function body that
owns something sits in a binding's value. An `(Option Game)` local held
across an early return leaked its box with the flag on, and the same shape
written by hand leaked with no flag at all.

## Tests

`tests/fixtures/return-in-let-init-frees-scope-boxes` (leak-checked), and
probes `n156` and `n163` under `tools/spike/probes/`.
