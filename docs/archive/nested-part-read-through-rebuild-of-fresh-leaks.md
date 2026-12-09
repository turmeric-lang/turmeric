# nested-part-read-through-rebuild-of-fresh-leaks

> Status: resolved 2026-12-06. Fixture: `owned-part-read-over-rebuild-of-fresh`
> (leak-checked).

Severity: low (a leak under `--enable=owned-containers`, never an early
free). A struct that nests an inline part of containers,
`(defstruct Out [inn : In tag : (Vec int)])`, built fresh and handed
straight to a function that hands it back, `(keep-out (mk-out))`, is no
fresh source for a read of it: every container it holds leaks. The same
struct read straight off the builder, `(.zs (.inn (mk-out)))`, through a
named local, `(let [o (mk-out) p (keep-out o)] ...)`, or a flat struct
through the same kind of function, `(.tag (keep-flat (Flat ..)))`, is
freed.

## Repro

```turmeric
(defstruct In [zs : (Vec int)])
(defstruct Out [inn : In tag : (Vec int)])
(defn mk-out [] : Out (Out (In (vec-of 1 2 3 4)) (vec-of 5)))
(defn keep-out [o : Out] : Out o)
(defn k1 [] : int (vec-len (.tag (keep-out (mk-out)))))
(defn k2 [] : int (vec-len (.zs (.inn (keep-out (mk-out))))))
(defn main [] : int
  (println (k1))
  (println (k2))
  0)
```

Under `--enable=owned-containers` with the leak check, `k1` leaks the Vec
of `tag` and `k2` both Vecs. Until 2026-12-06 `k2` did not compile at all
under the flag (the C named an undeclared `__ov_xfer_t`); fixture
`owned-part-read-over-rebuild-of-fresh` pins that it builds and runs.

## Root cause

`elab_owned_hoist_fresh_field_src` (`src/compiler/elab_owned.c`) asks
`ov_struct_whole_fresh` of the read's struct when the read is elaborated,
and for `(keep-out (mk-out))` of the nested `Out` the answer is no (a flat
struct's rebuild over a fresh builder says yes). Probed with a trace at
the hoist's main decline: `wf=0` on the read's first elaboration, then the
read only meets the `__ov_xfer_*` lets `ov_rebuild_leftovers` binds, which
it declines as `let`-valued sources.

## Fix directions

1. Find which of `owned_rebuilds` / `owned_struct_deep` `keep-out` lacks
   for a nested struct when the caller's read is elaborated (or whether
   the facts are only final after the owned-facts cycle re-runs), and make
   `ov_struct_whole_fresh` / `ov_struct_deep_fresh` answer as they do for
   the named-local successor shape.
2. Then let the read accept the `__ov_xfer_t`/`__ov_xfer_res` `let` that
   `ov_rebuild_leftovers` makes of a rebuild over a fresh source as the
   rebuild itself (its value is the struct whole).

Found fixing `struct-sum-field-handed-out-leaks`' moved-into-a-rebuild
read (owned-containers-plan P5, 2026-12-06).

## Fix

Fix direction 1's guess was wrong: `keep-out`'s facts were final and
right (`owned_rebuilds`, `owned_struct_deep`). Every shape that bound the
call -- `(let [o (keep-out (mk-out))] ...)` too, not only the read --
leaked the part's Vec, because a scope binds a rebuild over a fresh
source as `(let [__ov_xfer_t SRC __ov_xfer_res (keep-out __ov_xfer_t)]
(do __ov_xfer_res <drops>))` (`ov_rebuild_leftovers`), and its value,
`__ov_xfer_res`, was marked as handing on the struct's top level
(`owned_whole_xfer`) but never its parts (`owned_xfer_deep`). It now is,
when the rebuild is deep and the source's parts were fresh. With that,
`(.tag ...)`, a bound local, a `let` value and a push all free every
container, and the push of `(let [o (mk-out)] (keep-out o))` is no longer
refused (TUR-E0719).

One shape needed fix direction 2 as well: a field of the part read as a
function's value, `(defn f [] : (Vec int) (.zs (.inn (keep-out
(mk-out)))))`. The outer read, reaching through the part read
`elab_owned_hoist_fresh_field_src` had bound out, put back that read's
source -- now the scope's xfer `let` -- and declined any `let`-valued
source, so only the part was bound and the function returned no fresh
Vec. The hoist now accepts that `let` as the rebuild (`ov_is_xfer_let`).

Still leaking, filed apart: a rebuild whose new part comes from a global
or a second parameter
([rebuild-with-part-from-elsewhere-leaks](../reported/rebuild-with-part-from-elsewhere-leaks.md)).
