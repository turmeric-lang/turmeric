# rebuild-with-part-from-elsewhere-leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/rebuild-with-part-from-elsewhere-leaks.0.tur` leaks 280 B with no flag, leaks 280 B with `owned-containers` and is refused (TUR-E0724) with `owned-sig`. Of the 1 fixture this report names, built with `owned-sig` and none of their own flags: 1 run clean. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh rebuild-with-part-from-elsewhere-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

Severity: low (a leak under `--enable=owned-containers`, never an early
free). A function that rebuilds a struct from its parameter but takes the
new inline part from somewhere else -- a global, or a second parameter --
is no rebuild to the ownership pass, so a fresh struct handed to it leaks
every container: the part it replaces and the field it keeps.

## Repro

```turmeric
(defstruct In [zs : (Vec int)])
(defstruct Out [inn : In tag : (Vec int)])
(def gin : In (In (vec-of 7 7 7)))
(defn mk-out [] : Out (Out (In (vec-of 1 2 3 4)) (vec-of 5)))
(defn put-g [o : Out] : Out (Out gin (.tag o)))
(defn put-i [o : Out i : In] : Out (Out i (.tag o)))
(defn a1 [] : int (let [o (put-g (mk-out))] (vec-len (.tag o))))
(defn a3 [] : int (let [o (put-i (mk-out) (In (vec-of 1)))] (vec-len (.zs (.inn o)))))
(defn main [] : int
  (println (a1))
  (println (a3))
  0)
```

Under `--enable=owned-containers` with the leak check, `a1` leaks both
Vecs `(mk-out)` built (its `tag` lives on in `o`, unowned), and `a3` leaks
those two and the `In` it was handed. The global is never freed, as it
must not be. The rebuild that builds its new part itself, `(Out (In
(vec-of 9)) (.tag o))`, is freed (fixture
`owned-part-read-over-rebuild-of-fresh`).

## Root cause

`ov_infer_rebuild` (`src/compiler/elab_owned.c`) takes a function for a
rebuild only when every field of the struct it returns is the source's, or
fresh (`ov_rb_tail` / `ov_rb_ctor_fields`). A field from a global is
neither, so `put-g` is no rebuild and its result no fresh struct; a field
from a second parameter is a part parameter, which `owned_part_param_mask`
covers only for a function built over part parameters alone (no source).

## Fix directions

1. `put-i`: a rebuild over a source plus part parameters -- the result
   owns the source's kept fields and the part argument's containers where
   the argument is fresh (`ov_part_args_fresh`), and the scope frees the
   source's replaced part (`ov_rebuild_leftovers`).
2. `put-g`: partial ownership -- the result owns `tag` but not `inn`. A
   local bound to it could drop the owned leaves alone (as a struct local
   over a held local does); a push of it must stay refused.

Found closing `nested-part-read-through-rebuild-of-fresh-leaks`
(owned-containers-plan P5, 2026-12-06).
