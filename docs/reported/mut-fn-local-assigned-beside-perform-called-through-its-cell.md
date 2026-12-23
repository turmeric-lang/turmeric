# A `^mut` function-valued local assigned in a branch that performs is called through its cell's address

**Status: open.** Not started.

**Severity:** high (a segmentation fault with no flag and no `unsafe`, in a
well-typed program). Base compiler, effects backend. Found 2026-12-23 by the
ownership generator (`tools/spike/owned-fuzz.py`, seed 38 program 163 of its
second standing run; run 61 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
`--enable=owned-sig` builds the same program and it crashes the same way.

## Repro

```turmeric
(defeffect Ask [n : int] : int)
(defn adder [k : int] : (fn [int] int) (fn [x : int] : int (+ x k)))
(defn case0 [] : int
  (let [^mut f19 : (fn [int] int) (adder 8)]
    (do (println (f19 8))
        (if (> (vec-len (vec-of 1)) 5)
          (do (set! f19 f19)
              (println (perform (Ask 1)))
              0)
          (do (println 5)
              0))
        0)))
(defn main [] : int
  (println (handle (case0) (Ask [n] r) (resume r (+ n 98))))
  0)
```

Expected `16 5 0`. It prints nothing and dies with a segmentation fault at
the first call, `(f19 8)`. The branch with the `set!` is never taken.

| Change | Result |
| --- | --- |
| as above | segmentation fault |
| `(set! f19 (adder 2))` in place of `(set! f19 f19)` | segmentation fault |
| a `match` on a global `Option` in place of the `if` | segmentation fault |
| no `set!` in the branch that performs | `16 5 0` |
| the `set!` in the branch, the `perform` after the `if` | `16 5 99 0` |

## Root cause

A `^mut` local assigned where the continuation is captured is kept in a
heap cell on the effects path, and the binder is the cell's address:

```c
int64_t *f19_13;
f19_13 = (int64_t *)__dk_cell_new(sizeof(int64_t)); *f19_13 = __cell_init0;
int64_t __ps_209 = ((*( tur_thunk_int64_t_int64_t_t *)((void *)(intptr_t)(f19_13)))
                        ((void *)(intptr_t)(f19_13), INT64_C(8)));
```

The call reads the code pointer out of the cell itself and passes the cell
as the closure. It has to go through `*f19_13`, as the `set!` beside it
does (`(*f19_13) = (*f19_13);`). So the call site of a function-valued
local does not go through the by-reference read (`is_byref_mut`,
`src/compiler/emit_cps_ir.c`) that a plain read of the same local does.

## Fix directions

- Where the effects emitter lowers a call whose callee is a local, read a
  by-reference `^mut` binder through its cell, as the value read does.
- A fixture with the table above.
