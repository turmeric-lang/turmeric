# The comparator `.eq?` writes for nested containers is boxed and never freed

**Severity:** low (leak, 24 bytes per comparison; no flags needed).
Filed 2026-12-18, found writing probes for the owned-sig spike.

## Repro

```turmeric
(defn main [] : int
  (let [v (vec-of (vec-of 1) (vec-of 2))
        w (vec-of (vec-of 1) (vec-of 2))]
    (println (if (.eq? v w) 1 0))
    (vec-free (vec-get v 0)) (vec-free (vec-get v 1)) (vec-free v)
    (vec-free (vec-get w 0)) (vec-free (vec-get w 1)) (vec-free w))
  0)
```

Built with `-fsanitize=address` and run with leak detection on, this prints
`1` and then reports one 24-byte allocation from `main` that is never freed.
Each further `.eq?` on such a pair leaks another. The same box leaks for
`.eq?` on a map keyed by strings (`(Map cstr int)`), which takes the same
path.

## Root cause

`try_synth_recursive_eq` (`src/compiler/elab_typeclasses.c`) builds the
helper call -- `vec-eq?`, `map-eq-k?` -- as an `EX_CALL` node of its own and
wraps the value comparator in `EX_FN_TO_FAT` through `box_synth_comparator`
(line 394). That call does not go through `elab_call`, which is where a fat
shim handed to a parameter that only calls it gets `stack_ok` (a box on the
C stack for the call's frame). So the emitter mallocs the box, and nothing
frees it: the helpers take the comparator `^borrow`.

## Fix directions

- Set `stack_ok` on the shim `box_synth_comparator` makes. Every helper the
  synthesis calls invokes the comparator during the call and does not keep
  it (`vec-eq?`, `map-eq-raw?` and `map-eq-raw-k?` declare it `^borrow`;
  `map-eq?` and `map-eq-k?` pass it straight to those).
- Or route the synthesized call through `elab_call`'s argument handling, so
  it gets whatever a hand-written `(vec-eq? v w cmp)` gets.

Either way the emitted C changes for every fixture that compares nested
containers, so the snapshots regenerate in the same change.

With `--enable=owned-sig` the box is a constant since 2026-12-26 and
nothing leaks (`tools/spike/probes/n106.tur` expects clean). With no
flag it leaks as described, so this report stays open.
