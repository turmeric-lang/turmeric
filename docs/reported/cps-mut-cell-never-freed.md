# cps-mut-cell-never-freed

**Severity: low (leak, 8-16 B per `let` and what the cell holds).** Found
2026-12-10 while pinning `mut-rc-captured-by-lambda-effects`.

A `^mut` local that a lambda captures lives in a heap `TurMutCell`
(aggregate-mut-captured-by-lambda-copied-compiled). The direct emitter frees
the cell when its `let` ends (`let_binding_mut_cell_freeable`,
`emit_mut_cell_box_free`, `src/compiler/emit_expr.c`). A function lowered by
the CPS backend never does: `src/compiler/emit_cps_ir.c` has no cell reap at
all, so the cell leaks, and with it what the cell owns -- a wide box, or the
count of an rc. Never an early free.

## Repro

```turmeric
(defeffect Ask [] : int)
(defn main [] : int
  (let [^mut r 1 f (fn [] : int r)]
    (set! r 4)
    (println (f)))
  (println (handle (+ 1 (perform (Ask))) (Ask [] k) (resume k 33)))
  0)
```

The `handle` puts `main` on the CPS backend; LeakSanitizer reports the cell
(8 bytes). Without the `handle` line the program is leak-free.

## Fix direction

Give the CPS let reap the direct emitter's rule: a cell its `let` may free
(`let_binding_mut_cell_freeable`, which the CPS side would have to consult
for its own idea of which envs the `let` reaps, as
`emit_let_try_spawn_copy` does with a `freeable` callback) is freed, through
`emit_mut_cell_box_free`, at each exit of the `let`'s scope -- including the
continuation a perform inside it resumes into.
