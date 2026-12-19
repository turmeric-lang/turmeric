# A closure an owned place drops leaves its captured `^mut` cell behind

> Status: resolved 2026-12-19, for the shapes below (fix direction 2, a
> counted cell). The repro is leak-free under `--enable=owned-containers`.
> The shapes listed under "What still leaks" keep the old leak.

**Severity: low (a leak of 8 bytes, 16 for an `any`, per evaluation of the
`let` whose `^mut` the dropped closure captured).** Under
`--enable=owned-containers` a `set!` of a closure-holding global (a `(fn ...)`
global, a struct field, a Vec or Map element, a sum's constructor) drops the
closure it replaces, and a `^thread-local` place drops its last closure at
thread exit. The closure's env is freed, but a `^mut` the closure captured
lives in a shared heap cell (`TurMutCell`) that the env does not own, so the
cell is orphaned. Without the flag the whole closure leaks (env and cell), so
this is a smaller leak than before, not a new one.

## Repro

```turmeric
(def ^mut g : (fn [int] int) (fn [x : int] : int x))
(defn install [k : int] : nil
  (let [^mut n k]
    (set! g (fn [x : int] : int (+ x n)))
    (set! n (+ n 1))))
(defn main [] : int
  (install 1)
  (install 2)
  (install 3)
  (println (g 10))
  0)
```

Built with `-fsanitize=address` and `--enable=owned-containers`:
`16 byte(s) leaked in 2 allocation(s)`, both in
`ctor_TurMutCell_TurMutCell__int`. Those are the cells of the first two
`install` calls, whose closures the next `set!` dropped. Without the flag the
program leaks 64 bytes in 4 allocations.

The same cell is orphaned when a `^thread-local` place's thread exits holding
a closure that captured a `^mut` of the thread's own `let` (a `while`
counter, say).

## Root cause

`elab_let_mut_to_cell` (elab_forms.c) moves a `^mut` that a lambda captures
into a `:heap` cell. The `let` frees the cell at its scope end only when
`let_binding_mut_cell_freeable` (emit_expr.c) proves every capturing closure
dead by then. A closure stored into a global escapes, so the cell is kept.
The closure env drop glue never touches a `:heap` capture, so nothing frees
the cell when the owned place later drops the closure.

## Fix directions

1. Move the cell into the env when the closure is its last owner: one
   closure captures it, and the `let` does not read or write it after
   creating that closure (the `make-counter` shape). The env's drop glue then
   frees the cell. Does not cover the repro above, whose `let` writes `n`
   after the capture.
2. Count the cell: make it an rc block that each capturing env and the `let`
   hold, released by the env glue and at the `let`'s scope end. Covers every
   shape, at an increment per capture.

## Resolution (2026-12-19)

Fix direction 2, limited to cells that can be counted safely. Every
`TurMutCell` box now carries a `uint64_t` count after the struct, at the
8-byte-rounded offset. The constructor sets it to 1, which is the `let`'s own
count (`emit_heap_ctor_body`, emit_core.c). At the end of elaboration,
`emit_cell_count_decide` (emit_expr.c, called from elab_toplevel.c) marks a
cell `Binding.cell_counted` when all of these hold:

- the cell is not freed some other way (`owned_by_capture`, shared, or
  `let_binding_mut_cell_freeable`);
- its value type is ground and pointer-shaped, and is not a wide box or an rc;
- every use of the cell in the `let` is a read or a write of its field, or a
  capture by a closure that `closure_cell_capture_can_be_counted` accepts;
- no capture happens through a nested `defn`, a `defer`, inline C, or a
  scheduling or control form (async, gen, handler, shift/reset, call/cc, stm,
  select, letrec, ...).

A counted cell then works like this:

- the env fill takes a count (`emit_mut_cell_retain`);
- both env drop-glue twins (emit_expr.c, emit_fns.c) give one back;
- the `let` gives its count back on its normal exit;
- a CPS `let` gives its count back from the DK reap
  (`emit_let_mut_cell_freeable` / `emit_dk_cell_reap`).

The last release frees the cell, and any wide box it holds. Counts are atomic
(`TUR_ATOMIC_ADD_FETCH_U64`). Counting is on only when
`cps_program_resumes_once()`, so a multi-shot, shared-library or split build
counts nothing.

### What still leaks

All of these keep the old leak:

- a `let` in tail position, whose release would run after its value is
  needed;
- a `let` whose body has an early return or a throw;
- a cell that is generic, or holds a wide box or an rc;
- a cell captured by anything outside the list above;
- every cell in a multi-shot program.

The cost is 8 bytes on every `TurMutCell`, and on a leaked cell too. Flag
off, the repro leaks 80 bytes instead of 64.

### Measured

- The repro under `--enable=owned-containers` went from 16 bytes in 2
  allocations to none.
- `owned-vec-push-moves` is leak-free under both ownership flags (it was
  8 bytes).
- An ASan old-vs-new sweep covered every fixture that counts a cell, 14
  hand-written attacks (closures kept in globals and vectors, returned,
  nested, called after a resume, float and string cells), and 3 flag
  settings. The stdout was the same in every run, and ASan reported no
  errors.
- Probe files: `tools/spike/probes/n237.tur` through `n249.tur`.
