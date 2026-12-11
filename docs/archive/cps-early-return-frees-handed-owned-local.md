# cps-early-return-frees-handed-owned-local

Severity: high under `--enable=owned-containers` (a use-after-free on the
default owned build of any CPS-coloured function); flag-off unaffected.
Found and fixed 2026-12-11.

## Repro

```turmeric
(defn ap [v : (Vec int) f : (fn [int] int)] : int (f (vec-len v)))
(defn early [d : bool] : (Vec int)
  (let [s (vec-of 6 6)]
    (when d (return s))
    (println (ap s (fn [x : int] : int (+ x 1))))
    (vec-of 1)))
(defn main [] : int
  (println (vec-len (early true)))
  0)
```

`early` calls a closure parameter, so the CPS pass colours it. Under ASan the
caller's `vec-len` reads a freed Vec.

## Root cause

A `__cps` function has no defer frame, so an early `return` runs the scope
exits it leaves (`cps_return`, `src/passes/cps_ir.c`). It skipped an
injected drop only when it could name the drop's root local
(`open_exit_glue_root`: `(drop! x)`, `(rc/drop x)`, ...). An
owned-containers drop -- `(vec-free-o s bits)`, or a sum's
`(match s (Ok x) (vec-free-o x ..) ..)` -- names none of those, so the
`return` that hands `s` on ran its free first. The direct emitter skips it
through `drop_glue_handed_by_return` over `return_.owned_hands`.

## Fix

The open exits carry their EX_DEFER node, and `open_exit_skipped` asks
`drop_glue_handed_by_return` too. Fixture `owned-early-return-in-cps-fn`
(leak-checked): a Vec local, a `(Result (Vec int) cstr)` local, and a second
local dropped on the return path.
