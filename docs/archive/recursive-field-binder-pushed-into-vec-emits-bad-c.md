# A recursive-field match binder pushed into a `Vec` emits bad C

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/recursive-field-binder-pushed-into-vec-emits-bad-c.0.tur` does not build with no flag, does not build with `owned-containers` and does not build with `owned-sig` (which says TUR-W0731). Of the 2 fixtures this report names, built with `owned-sig` and none of their own flags: 2 run clean. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh recursive-field-binder-pushed-into-vec-emits-bad-c`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

> Severity: medium (valid program, cc error; flag-independent)
> Found: 2026-12-16, writing `owned-dsum-take-moves-binder-out`
>
> **Resolved 2026-12-25.** See "Fix" at the end.

## Summary

A `match` arm binds a boxed recursive field as `const T *` (the SR4 borrow,
`sr4-byvalue-recursive-sum-walk-copies-per-link`). Pushing that binder into a
`Vec` heap-promotes it with `*box = r;`, which assigns a pointer to a struct,
and then boxes the box a second time:

```turmeric
(defdata L (Nil) (Cons int L))
(defn mkf [n : int] : L (if (= n 0) (Nil) (Cons n (mkf (- n 1)))))
(defn tl [l : L] : int
  (let [k (vec-new)]
    (match l
      (Cons x r) (do (vec-push! k r) (vec-len k))
      (Nil)      0)))
(defn main [] : int (println (tl (mkf 3))) 0)
```

```
error: incompatible types when assigning to type 'tur_adt_L' from type 'const tur_adt_L *'
error: invalid type argument of unary '*' (have 'long int')
```

The emitted C:

```c
const tur_adt_L *r_33 = (const tur_adt_L *)(intptr_t)(__scrut->as.Cons._1);
...
tur_adt_L *__t226 = (tur_adt_L *)malloc(sizeof(tur_adt_L));
*__t226 = r_33;
tur_adt_L *__t227 = (tur_adt_L *)malloc(sizeof(tur_adt_L));
*__t227 = (*((int64_t)(intptr_t)(__t226)));
vec_hypush_ex((int64_t)(intptr_t)(keepl_21), (int64_t)(intptr_t)(__t227));
```

`tur --interpret` prints `1`. The Vec can be a local or a `^mut` global.
With `--enable=owned-containers` a sum whose node reaches a container (a
`(Vec int)` head) compiles, since the owned pass hands the push the binder
through its own route; an `int` head fails either way.

A by-value parameter of a carrier sum pushed whole fails the same way with
the flag off. It is pass-by-pointer as well:

```turmeric
(defdata D (Drag (Vec int) int) (Stop))
(def ^mut kd : (Vec D) (vec-new))
(defn keep [d : D] : int (do (vec-push! kd d) 1))
```

That emits `*__t224 = d;` with `d` a `const tur_adt_D *`. Found 2026-12-17,
writing `owned-csum-param-kept-on-one-path`.

## Root cause

`emit_carrier_bridge_escaping` (`src/compiler/emit_core.c`, the heap-promote
near line 11540) copies the value in hand into a `T *` cell. Its normalize
step only bridges a value recorded as an `int64_t` carrier, so a
pass-by-pointer binder (`emit_expr_is_pbp_param`) reaches the copy as a
pointer. The second box seems to come from the type-variable argument of
`vec_hypush_ex` promoting the already-promoted word.

## Fix directions

- Deref a pass-by-pointer binder before the copy (`*box = *r;`), as the
  `set!` of a global already does for the same binder
  (`emit_stmt.c`, "global-mut-cell-of-byvalue-adt-or-fn-emits-bad-c (repro 1)").
- Find which caller promotes twice, and pass the first box through.
- Fixture: the repro above, with `requires.leak-check` off (the pushed
  element is owned by nobody).

## Fix (2026-12-25)

Both errors came from one arm. The argument walk of a call
(`emit_value_dispatch`, `src/compiler/emit_expr.c`) boxes a by-value sum
headed for an `int64_t` carrier slot in its SR1 arm, and that arm handed the
escaping bridge `raw` as it stood. For a pass-by-pointer value `raw` is the
pointer, so the bridge wrote `*box = r;`. The walk's later pass-by-pointer
step then did what it does for every such argument, dereferenced `raw`,
which by now was the box word, and the by-value-tail seam boxed the result
again. That is the second box the report could not place.

The struct arm a few lines below already had the answer
(`vec-push-byvalue-struct-param-emits-unbridged-pointer`): hand the bridge
the pointee, `(*(r))`, and mark the argument as already a carrier word so
the later deref is skipped. The sum arm now does the same. One box, filled
from the pointee:

```c
tur_adt_L *__t211 = (tur_adt_L *)malloc(sizeof(tur_adt_L));
*__t211 = (*(r_12));
vec_hypush_ex(..., (int64_t)(intptr_t)(__t211));
```

`tests/fixtures/recursive-field-binder-pushed-into-vec` pins the two repros
and reads the elements back: a binder pushed into a local Vec, a sum
parameter pushed into a `^mut` global (an `int` head and a `(Vec int)`
head), and a binder pushed on one path of an `if`. Compiled, `tur jit` and
`--interpret` print the same. Under ASan there are no errors, with
`--enable=owned-containers` or without; the elements leak, as the report
expected (528 bytes in 21 allocations for the fixture's program either
way).
