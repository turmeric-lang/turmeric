# owned-container-in-mut-cell-never-dropped

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/owned-container-in-mut-cell-never-dropped.0.tur` leaks 224 B with no flag, runs clean with `owned-containers` and runs clean with `owned-sig`. Of the 2 fixtures this report names, built with `owned-sig` and none of their own flags: 2 run clean. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh owned-container-in-mut-cell-never-dropped`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

Severity: low (a leak under `--enable=owned-containers`; no wrong answer, no
use-after-free). A `^mut` container local that a lambda captures lives in a
shared `TurMutCell` (aggregate-mut-captured-by-lambda-copied-compiled). The
cell owns its container only in the shapes below. Outside them, neither the
value a `set!` replaces nor the cell's last value is freed.

## Fixed (2026-12-12): the cell owns its container

Since `ov_cell_own` (`src/compiler/elab_owned.c`, called from
`ov_scope_drops` on the compiled path), the cell owns its container when all
of these hold:

- it was built from a fresh container whose elements cannot hold one;
- each read of its value, `(.v cell)`, is an argument of a static call that
  lends it and whose result cannot hold a container;
- no other argument of that call can write the cell (`ov_cell_touches`): no
  `set!` of it, and no lambda over it;
- each `set!` of it, the `let`'s or a lambda's own, stores a fresh
  container;
- each lambda that captures it is bound by the `let` (or by a nested `let`,
  such as the temp a literal argument is bound to), and it is only called,
  either by the `let` or by a callee whose parameter only calls it
  (`ov_param_only_called`).

When the cell owns its container, a `set!` drops the container it replaces
(`emit_set_field_stmt`). The new value is built first, so a lambda it runs
that writes the cell is dropped from correctly. Every free of the cell drops
the last value through `tur-owned-drop-word`: the scope exit, the env release
and the CPS reap all go through `emit_mut_cell_box_free`. Fixture:
`owned-container-in-mut-cell-dropped`.

```turmeric
(defn twice [h : (fn [] int)] : int (+ (h) (h)))
(defn main [] : int
  (let [^mut v (vec-of 1 2)
        f      (fn [] : int (do (set! v (vec-of 4 5 6 7)) (vec-len v)))]
    (set! v (vec-of 1 2 3))
    (println (twice f)))          ; 8, every Vec freed
  0)
```

## Still open: every other shape leaks

All of these are leak-only and correct:

- **A read beside a write:** `(vec-get v (f))` with `f` a writer, or
  `(get2 v f)`. Since 2026-12-13 the cell read is spilled ahead of a later
  argument that runs code (`mut-container-arg-read-after-later-argument-sets-it`),
  so it holds the old container while the write runs. Freeing it there would
  need the write to leave the old value alone while a read holds it, as the
  owned walk does for a plain `^mut` (`n_eborrow`).
- **A lambda that is stored or returned,** or handed to a callee that may
  keep it. The cell then lives as long as the closure does.
- **A read of the value goes anywhere but a lending call with a
  container-free result:** `(let [w (keep v)] ...)`, or `(grow v)` returning
  a Vec.
- **A lambda over the cell nested inside another lambda,** or bound by a
  `letrec`.
- **Elements that can hold containers:** a `(Vec (Vec int))`.
- **A container inside a cell-held struct or sum.** A struct or sum that holds
  no container is freed: `mut-struct-captured-by-lambda-freed`.
- **A program that resumes a continuation twice** keeps all owned drops off
  (`cps_owned_drops_kept`).

## Fix directions

1. Once arguments are read in order, a read beside a write can be accepted
   when the write comes first. A read before a write would still have to
   copy the word before the write frees it.
2. A cell whose lambda escapes is a counted cell: the last of the closures to
   go drops it (`closure-stored-beyond-its-let-has-no-owner`).
