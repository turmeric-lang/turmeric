# mixed-container-closure-sum-local-partly-leaks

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
  base drop skips a `^mut` sum.
- `early` leaks the local on the path that does not return it: the
  per-path hand-off (`ov_hand_leaves`) is the optional container's and the
  deep sum's, not a carrier sum's.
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
2. Early return: give a carrier sum local the hand-off leaves the optional
   container has.
3. Fresh argument: done (see above).

Found finishing the `(Vec (Result C E))` element kind
(owned-containers-plan P7, 2026-12-06).
