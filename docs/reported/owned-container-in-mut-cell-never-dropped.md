# owned-container-in-mut-cell-never-dropped

Severity: low (a leak under `--enable=owned-containers`; no wrong answer, no
use-after-free). A `^mut` container local that a lambda captures lives in a
shared `TurMutCell` (aggregate-mut-captured-by-lambda-copied-compiled). The
owned-containers drops do not follow it into the cell, so neither the value a
`set!` replaces nor the cell's last value is freed.

## Repro

```turmeric
(defn main [] : int
  (let [^mut v (vec-of 1 2) f (fn [] : int (vec-len v))]
    (set! v (vec-of 1 2 3))
    (println (f)))                ; 3
  0)
```

`tur --enable=owned-containers build` and run under LeakSanitizer: both Vecs
leak (112 bytes). The same local without the lambda frees both. Before the
cell promotion the compiled program read a stale copy (`2`), and one shape
(the lambda's `set!` of the local) freed a Vec the local still pointed at.

A struct or sum in the cell that holds no container is freed (the cell's
`set!` frees the wide box it replaces; the cell free frees the last:
`mut-struct-captured-by-lambda-freed`). A container leaks the same way
inside a cell-held struct or sum.

## Root cause

The owned walk (`ov_scope_walk` / `ov_ok` / `ov_mut_set_accept`,
`src/compiler/elab_owned.c`) tracks a local through the EX_VAR uses of its
binding. A cell-promoted local is read as `(.v cell)` (EX_GET_FIELD over the
hidden `is_mut_cell` binding) and written as an EX_SET_FIELD flagged
`mut_cell_write`, so the walk never sees it; every owned path skips
`is_mut_cell` bindings on purpose so it never frees one the cell still
holds. The R1 refusal for a push of the cell's value (`ov_own_arg_refusal`,
`errors/owned-mut-captured-pushed-by-lambda`) is what keeps that sound.

## Fix directions

1. Teach the walk the cell shape: a `(.v cell)` read is a use of the local,
   a `mut_cell_write` EX_SET_FIELD is its `set!` (free the old value through
   `ov_container_desc`, as `ov_mut_set_accept` does), and the cell's free --
   at scope exit, or in the env free of the lambda that owns the cell --
   drops the last value with `tur-owned-drop-word`.
2. The lambda's own `set!` of the cell runs in another function: its free
   must use the same descriptor, and must not run while a read of the cell's
   value is held (the R2 rule applies to the cell's value as to a place).
