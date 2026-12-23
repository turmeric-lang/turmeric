# owned-sig: a value that may be either of two locals leaks both, with no warning

**Status: open.** Not started. A second shape, through a call, was added
2026-12-23.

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

## Second shape: a call whose value is either argument (2026-12-23)

```turmeric
(defn maybe-vec [n : int] : (Option (Vec int))
  (if (< n 0) (None) (Some (vec-of n n))))
(defn grow [k : int] : int
  (let [o (maybe-vec k)
        d (vec-of 1 2 3)]
    (vec-len (unwrap-or o d))))
(defn main [] : int
  (println (grow 2))
  (println (grow -2))
  0)
```

Prints `2 3`. With `--enable=owned-sig` it leaks 112 bytes and says nothing;
with the flag off, 168. `TUR_OSIG_TRACE=1` says `unfreed given 'd'`. The
library's `unwrap-or` hands back its first argument's payload or its second
argument, so the same join happens inside the callee's summary. The fixture
`owned-unwrap-or-callee-changes-value` is this shape: 10,584 bytes with no
warning (15,344 with the flag off, none under `--enable=owned-containers`).
It is one of the two programs of `tools/spike/owned-score.sh` that leak with
no warning; the other is the base compiler's.

With two fresh arguments, `(unwrap-or (maybe-vec k) (vec-of 1 2 3))`, both
are freed (the rule "a call's value may view two fresh arguments" in the
plan). The leak needs a named local among them.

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
