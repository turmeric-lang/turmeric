# owned-sig: a value that may be either of two locals leaks both, with no warning

**Status: open.** Not started.

**Severity:** low (silent leak, `--enable=owned-sig` only). Found 2026-12-22
writing probe `n447` of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md).

## Repro

```turmeric
(defdata P (PV (Vec int) (Vec int)) (PN))
(defn pick [k : int] : int
  (let [d (vec-of 7 8)
        o (if (> k 2) (PV (vec-of k 1) (vec-of k 2 3)) (PN))
        v (match o (PV a b) b (PN) d)]
    (+ (vec-len v) (vec-len d))))
(defn main [] : int
  (println (pick 1))
  (println (pick 5))
  0)
```

Prints `4 5` with and without the flag. With `--enable=owned-sig` it leaks
272 bytes and says nothing; with the flag off, 224. `tools/spike/probes/n447.tur`
is the same with `o` in an inner `let`.

## Root cause

`join_val` in `src/compiler/elab_ownsig.c`: two branch values that view
different roots join to a view of nobody, and both roots are given up
(`give`), so neither is freed. That is safe. But nothing tells the user, while
the other places this pass keeps a value do warn (TUR-W0721, TUR-W0725 to
TUR-W0730). The 48 extra bytes are the node of `o`, which the base compiler
frees and this pass takes over and then gives up.

## Fix directions

- Both are locals of scopes that outlive the value: keep both as owners and
  let the value view both (a view with two roots, stale when either goes).
  Then both are freed at their scope's end and nothing leaks.
- Failing that, warn, as the other kept values do.
