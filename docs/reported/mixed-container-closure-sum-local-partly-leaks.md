# mixed-container-closure-sum-local-partly-leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/mixed-container-closure-sum-local-partly-leaks.0.tur` leaks 192 B with no flag, leaks 24 B with `owned-containers` and leaks 24 B with `owned-sig`. Of the 3 fixtures this report names, built with `owned-sig` and none of their own flags: 3 run clean. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh mixed-container-closure-sum-local-partly-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

Severity: low (a leak under `--enable=owned-containers`, never an early
free). A by-value sum local whose constructors hold a container on one arm
and a closure on another -- `(Result (Vec int) (fn [int] int))` -- is now
dropped when it is bound fresh and read in its scope (fixture
`owned-mixed-sum-local-dropped`). Three shapes leaked part of it; the third,
a fresh argument, is fixed (2026-12-11, below).

## Repro

```turmeric
(defn mk [n : int] : (Result (Vec int) (fn [int] int))
  (if (> n 0) (ok (vec-of n n)) (err (fn [x : int] : int (+ x n)))))
(defn rd [r : (Result (Vec int) (fn [int] int))] : int
  (match r (Ok v) (vec-len v) (Err g) (g 10)))
(defn mutl [] : int
  (let [^mut s (mk 3)]
    (set! s (mk -4))
    (set! s (mk 5))
    (rd s)))
(defn early [d : bool] : (Result (Vec int) (fn [int] int))
  (let [s (mk 6)]
    (when d (return s))
    (println (rd s))
    (mk -1)))
(defn main [] : int
  (println (mutl))
  (println (rd (early true)))
  (println (rd (mk -2)))
  0)
```

Under `--enable=owned-containers` with the leak check:

- `mutl` leaks every value `s` held: a `^mut` local of this type is not an
  owned local (`ov_mut_optc_local` covers an `(Option C)` only), and the
  base drop skips a `^mut` sum. **Narrowed 2026-12-16:** `ov_mut_optc_local`
  takes a `^mut` carrier sum of containers too, so each `set!` frees the
  containers of the value it replaces and the scope frees the last
  (`owned-mut-container-sum-local-set`). A sum of containers only, such as
  `(Result (Vec int) cstr)`, is fully freed now. Here only the closures
  still leak, since the base drop still skips a `^mut` sum: 2296 B -> 528 B
  over 21 calls of `mutl`.
- `early` leaks the closures. Its containers are freed on both paths
  (the scope-exit drop is pushed after the `return`, which hands the local
  on). In a CPS-coloured `early` -- one that calls a closure, as `rd` here
  does -- the `return` used to run that drop first, a use-after-free, until
  2026-12-11
  ([cps-early-return-frees-handed-owned-local](../archive/cps-early-return-frees-handed-owned-local.md)).
  What still leaks is the closure half: the local's closure on the path that
  does not return it (the base drop declines a local a `return` hands on),
  and the closure the caller receives (`emit_init_owns_fresh_sum` does not
  take `(early ..)` for fresh, so the bound argument's base drop is off).
- `(rd (mk -2))` leaked the closure: the fresh argument's containers were
  freed after the call (`ov_csum_fresh`), but the base compiler's binding
  of a fresh closure-sum argument (`elab_call_bind_csum_args`) asked
  `elab_type_is_closure_sum`, which a sum that also holds a container is
  not. **Fixed 2026-12-11:** `elab_type_is_mixed_csum` admits such a sum
  under the flag, so the argument is bound and the base drop frees its
  closure; the binding carries the owned free of its containers
  (`elab_owned_csarg_drop`, the owned hoist's own checks), which no longer
  sees the argument. Fixture `owned-mixed-sum-fresh-arg-released`.

## Root cause

The two halves have two owners. The owned pass frees the containers
(`ov_csum_free_named` binds a local's closure fields `_`); the base drop of
a fresh by-value sum local frees the closures
(`let_binding_sum_closure_freeable`). Each shape above is one the second
owner, or both, does not reach.

## Fix directions

1. `^mut`: extend `ov_mut_optc_local`'s set!-patch and scope drop to a
   carrier sum local, freeing the old value's containers; the closures need
   the base drop to learn the same `set!` (or the owned free to take them
   when the base drop is off).
2. Early return: the closure half -- a per-path base drop of the local's
   closures, and a fresh-sum fact for a function whose value is a fresh
   local or a fresh call on every path.
3. Fresh argument: done (see above).

Found finishing the `(Vec (Result C E))` element kind
(owned-containers-plan P7, 2026-12-06).
