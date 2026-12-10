# cps-mut-cell-never-freed

**Severity: low (leak, 8-16 B per `let` and what the cell holds).** Found
2026-12-10 while pinning `mut-rc-captured-by-lambda-effects`.

**RESOLVED 2026-12-10.** The CPS pass registers a cell its `let` may free on
the outermost DK entry's reap list as soon as it is bound (`cell_reap_after`
in `cps_bind_let_init`, `src/passes/cps_ir.c`), as it does a cloneable
continuation. The emitter writes the registration (`emit_dk_cell_reap`,
`src/compiler/emit_expr.c`): a drop helper for the cell's type, emitted ahead
of the function -- the value it owns through `emit_mut_cell_box_free` (a
wide box, an rc's count), then the cell -- registered as reap kind 5, the
cell word noted for regions. Which cells: the direct emitter's
`let_binding_mut_cell_freeable`, asked with a perform read as no escape and a
sibling lambda judged by `closure_let_binding_escapes_reaped`
(`emit_let_mut_cell_freeable`): the free runs after every resume the entry
sees, so neither a perform nor a multishot resume lets the cell out. A cell
whose lambda outlives the `let` (stored in a global) is not reaped. Pinned
leak-checked by `tests/fixtures/cps-mut-cell-freed` (a multishot resume, a
performing loop, a wide struct, the global) and
`mut-rc-captured-by-lambda-effects` (an rc, now leak-checked).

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
