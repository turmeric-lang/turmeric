# A `match` binder of a `^mut` carrier sum global moved into an owner is a use after free

> Severity: high (heap use after free under `--enable=owned-containers`, no
> diagnostic)
> Found: 2026-12-17, probing `owned-csum-param-kept-on-one-path`

## Summary

A `match` arm on a `^mut` global of a carrier sum may hand the container it
binds to an owner: a `set!` of a container global, a push into a container,
or a new node that is pushed. The global keeps the same container, so the
first owner to free it leaves the global pointing at freed memory:

```turmeric
(defdata D (Drag (Vec int) int) (Stop))
(def ^mut gd : D (Drag (vec-of 1 2) 3))
(def ^mut gv : (Vec int) (vec-new))

(defn stash [] : int
  (match gd
    (Drag v k) (do (set! gv v) k)
    (Stop)     0))

(defn main [] : int
  (println (stash))
  (set! gv (vec-of 7))                                     ; frees gd's Vec
  (println (match gd (Drag v k) (vec-len v) (Stop) 0))     ; heap-use-after-free
  0)
```

With the flag the program reads freed memory. Without it, and under
`tur --interpret`, it prints `3` and `2`. A push into a `let`-bound Vec, `(do
(vec-push! kk v) 1)`, fails the same way once the Vec's scope drop frees it.
So does a new node over the binder, `(let [e (Drag v (+ k 1))] (vec-push! kk
e))`. A push into a `^mut` global Vec runs, but every call puts the same
container in it again.

The struct-place case of the same hole was fixed on 2026-12-06
([owned-struct-place-binder-moved](../archive/owned-struct-place-binder-moved.md)).

## Root cause

`ov_binder_shares` (`src/compiler/elab_owned.c`, the `owned_place_id` branch
near line 8510) answers why a binder may not be moved into an owner. It lets a
sum place's binder through, on the grounds that the place walk (R2) takes
that binder for the place and refuses it as a kept view. But R2 refuses only
a view held past a `set!` of the place, or handed back (TUR-E0720,
`errors/owned-global-sum-container-place-kept`). It never sees a move into
another owner, so nothing refuses one.

## Fix directions

- Refuse a sum place's binder in R1, as a struct place's is now ("it is bound
  by a `match` on a global's value, which the global keeps"). The exception
  is the place's own rewrite, `(set! gd (match gd (Drag v k) (Drag v (+ k
  1)) ..))`, which keeps what the new value holds. Check that
  `g_ov_place_self_value` / `g_ov_place_set_target` still let that through,
  and the `let`-bound form of it.
- Or make R2's place walk refuse a binder that reaches an owner, so both
  rules answer the same question in one place.
