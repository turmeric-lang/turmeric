# An owning local live across a `^multishot` perform is dropped once per run

> **Fixed 2026-12-06** -- refused as TUR-E0500. See [Fix](#fix).

**Severity:** medium (double free / use-after-free in emitted code, compiled
and `tur jit`; `^multishot` only). No diagnostic. One-shot handlers are
unaffected.

Filed 2026-11-29, split out of
[cps-cell-promoted-mut-shared-across-multishot-resumes](cps-cell-promoted-mut-shared-across-multishot-resumes.md)
when that report was closed: its last open row, "an owning struct cell", is
one shape of this, and the cell is not what makes it wrong.

## Repro

```turmeric
(defeffect Choose [] : int)
(defstruct Hold [n : int r : ref<int>])

(defn straight [] : int
  (let [h (Hold 1 (ref 100))
        v (perform (Choose))]
    (+ (.n h) (+ v @(.r h)))))

(defn main [] : int
  (println (handle (straight) (Choose [] ^multishot k) (+ (* 1000 (resume k 10)) (resume k 20))))
  0)
```

`tur run`: `free(): double free detected in tcache 2`. `tur jit`: ASan
`attempting double-free` in `dk_run_impl`. Per the effects guide's "What each
run sees" the answer is `111121` (each run reads `h` as the `perform` left
it).

The `^mut` cell form of it -- an owning struct promoted to a CPS cell, the
shape the cell report left open:

```turmeric
(defn lp-own [] : int
  (let [^mut i 0
        ^mut h (Hold 1 (ref 100))]
    (while (< i 1)
      (when (= i 0) (set! h (Hold (+ (.n h) 1) (ref @(.r h)))))
      (let [v (perform (Choose))] (set! h (Hold (+ (.n h) v) (ref @(.r h)))))
      (set! i (+ i 1)))
    (+ (.n h) @(.r h))))
```

prints `112040` (should be `112122`): the second run starts from the first
run's `h`, whose `ref` the first run's `set!` already released.

`tur --interpret` runs neither multishot: `ref` is not work-stack capturable,
so the handler falls back to the single-shot fiber runtime and the second
`resume` is refused.

## Root cause

A `^multishot` resume copies the captured frames (`dk_resume_into` /
`dk_invoke`, `src/compiler/emit_dk_runtime.c`), so a by-value owning local in a
frame env is duplicated word for word, and the scope-exit drop the elaborator
appended after the body runs in every copy. A promoted cell is the same story
one level down: shared, each run's `set!` releases the value the next run
starts from; re-celled by a byte copy (`__dk_cells_fresh`), each run would own
the same `ref`. That is why `byref_cell_is_recellable`
(`src/compiler/emit_cps_ir.c`) leaves an owning struct shared.

TUR-E0500's continuation walk (`ms2b_walk`, `src/compiler/elab_effects.c`)
refuses a unique / linear binding USED after a perform a `^multishot` clause
answers, but not one whose only later "use" is its own scope-exit drop.

## Fix directions

- Refuse it, as TUR-E0500 refuses the use: an owning binding (one with an
  injected scope-exit drop, or a drop-glue type) live across a perform a
  `^multishot` clause answers. Cheapest, and matches the existing rule; it
  needs a sweep for fixtures that rely on the shape today (a `String` local,
  refcounted, is the likely one -- check whether its copy is retained).
- Or give each run its own value: where the type has `Clone`, the frame copy
  and the cell re-cell call it (and the drop then balances). Types without
  `Clone` still need the refusal.

## Fix

The first direction: TUR-E0500 refuses the shape. `ms2b_walk`
(`src/compiler/elab_effects.c`) already walks a `^multishot` handle's body
for a unique binding used after a perform; it now also records the bindings
each `let` binds after the walk has seen a perform (`post[]`), and at an
injected scope-exit drop (an `EX_DEFER` with `is_drop_glue`, not an
owned-container drop) whose captured local was bound before the perform, it
reports that local:

```
error[TUR-E0500]: 'h' in 'straight' owns a value its scope frees, and is live
across a perform answered by a ^multishot handler -- each resume re-runs the
rest of the body, so the value would be freed once per run
note: bind 'h' after the perform, so each run makes its own
```

A `while` whose body performs is walked a second time with `post[]` reset,
so a `^mut` the loop carries from one iteration into the next perform (the
`lp-own` shape) is refused as well; a local bound inside the loop body after
its perform is not. The walk follows a perform into a callee as before (four
calls deep), and the callee's own drops are checked there.

Covered: a struct with a `ref` (or `rc`) field, an `rc` local, a `ref`
local, an owning `^mut` carried around a loop. A local bound after the
perform, and the same body under a one-shot handler, still build. A sweep of
the 74 fixtures that use `^multishot` found none that relied on the shape.

Alongside, `tur --interpret` no longer leaves the multishot path for an `rc`
local bound after the perform: `rc/drop` is transparent in `ws_has_perform`
(`src/turi/eval.c`), since `turi_rc_drop_value` only releases nested rc
counts and never runs user code.

The note does not suggest lending the struct by `^borrow`: a struct with a
`ref` field is refused in a performing function outright on the compiled
path, one-shot or not
([cps-struct-with-ref-field-in-performing-fn-refused](../reported/cps-struct-with-ref-field-in-performing-fn-refused.md)).

Fixtures: `errors/multishot-owned-local-dropped-per-run` (the three refused
shapes), `multishot-owned-local-bound-after-perform` (bound after, and
one-shot; leak-checked, both engines).
