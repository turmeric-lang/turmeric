# owned-container-in-mut-cell-never-dropped

Severity: low (a leak under `--enable=owned-containers`; no wrong answer, no
use-after-free). A `^mut` container local that a lambda captures lives in a
shared `TurMutCell` (aggregate-mut-captured-by-lambda-copied-compiled). The
cell owns its container only in the shapes below. Outside them, neither the
value a `set!` replaces nor the cell's last value is freed.

## Fixed (2026-12-12): the cell owns its container in the plain shape

Since `ov_cell_own` (`src/compiler/elab_owned.c`, called from
`ov_scope_drops` on the compiled path), the cell owns its container when all
of these hold:

- it was built from a fresh container whose elements cannot hold one;
- each read of its value, `(.v cell)`, is an argument of a static call that
  lends it and whose result cannot hold a container;
- each `set!` of it is the `let`'s own and stores a fresh container;
- each lambda that captures it is bound by the same `let` and only called.

When the cell owns its container, the `set!` drops the container it replaces
(`emit_set_field_stmt`, after the store). Every free of the cell drops the
last value through `tur-owned-drop-word`: the scope exit, the env release and
the CPS reap all go through `emit_mut_cell_box_free`. Fixture:
`owned-container-in-mut-cell-dropped`.

```turmeric
(defn main [] : int
  (let [^mut v (vec-of 1 2) f (fn [] : int (vec-len v))]
    (set! v (vec-of 1 2 3))
    (println (f)))                ; 3, both Vecs freed
  0)
```

## Still open: every other shape leaks

All of these are leak-only and correct:

- **The lambda writes the cell itself:**
  `(fn [] : int (do (set! v (vec-of 4 5 6 7)) (vec-len v)))`. The write runs
  in another function, and freeing what it replaces needs the R2 rule
  ("no read of the value is held across it") for the cell.
- **The lambda is passed, stored or returned:** `(twice f)` or returning `f`.
  The cell then lives as long as the closure does. The env-free path already
  drops an owning cell, but proving that no other run of the lambda reads a
  freed value needs the callee's lend facts for function arguments.
- **A read of the value goes anywhere but a lending call with a
  container-free result:** `(let [w (keep v)] ...)`, or `(grow v)` returning
  a Vec.
- **Elements that can hold containers:** a `(Vec (Vec int))`.
- **A container inside a cell-held struct or sum.** A struct or sum that holds
  no container is freed: `mut-struct-captured-by-lambda-freed`.

## Fix directions

1. For a lambda's own `set!`, use the same descriptor. Accept it when no read
   of the cell's value is held across a call to that lambda, which is the R2
   rule applied to the cell as a place.
2. For a lambda passed to a callee, accept a callee whose fact says it does
   not retain that function argument, so the call cannot keep the closure.
