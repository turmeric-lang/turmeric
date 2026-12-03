# A closure an owned place drops leaves its captured `^mut` cell behind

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
