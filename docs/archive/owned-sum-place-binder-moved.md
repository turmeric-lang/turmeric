# A `match` binder of a `^mut` carrier sum global moved into an owner is a use after free

> Severity: high (heap use after free under `--enable=owned-containers`, no
> diagnostic)
> Found: 2026-12-17, probing `owned-csum-param-kept-on-one-path`
> Status: **RESOLVED 2026-12-17** -- each route is TUR-E0719 now (see
> Resolution)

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

## Resolution (2026-12-17)

Fix direction 1, in R1, and the hole was wider than the report said.

- `ov_binder_shares` let through the binders of every kind of place, not only
  a sum place's: an optional container place, `(match go (Some v) ..)`, a
  deep sum place, `(match gl (Cons v r) ..)`, and the optional container or
  carrier sum field of a struct place, `(match (. h m) ..)`. Each moved into
  another owner was the same use after free. A binder of any global is now
  refused there ("it is bound by a `match` on a global's value, which the
  global keeps").
- A new node over the binder took another path, R1's constructor-value checks
  (`ov_csum_local_why`, for a carrier sum value: a push into a `(Vec D)`, a
  `set!` of a sum global or of a struct global's sum field). Those asked only
  `ov_local_shares`, which has no answer for a binder. So `(vec-push! kd (Drag
  v k))`, `(set! gd2 (Drag v 0))` and `(set! h (H (Drag v 0) 1))` stayed
  unsound after the first fix. That check now asks `ov_binder_shares` for a
  binder, and refuses one of a borrowed view or a lambda's parameter.
- On the same path, a binder of a parameter now consumes the parameter
  (`ov_binder_move_consumes`, called from `ov_csum_move` and `ov_sv_move`), as
  a binder moved itself does. A callee that pushes `(Drag v (+ k 1))` over its
  parameter's binder gave up a part of what its caller handed in, and neither
  side freed the argument. Now its caller hands it over and the callee frees
  it on the paths that keep nothing of it.

The place's own rewrite, `(set! gd (match gd (Drag v k) (Drag v (+ k 1))
..))`, was refused before the fix as well, in both its `set!` and its `let`
form (TUR-E0719 / TUR-E0720), so nothing that compiled before stops
compiling for that reason. A deep sum place's pop, `(set! gl (match gl (Cons v
r) r (Nil) (Nil)))`, still compiles: `r` is the place's own sub-node, which
the place walk takes, not a move into another owner.

Fixtures:

- `errors/owned-sum-place-binder-moved` covers eight routes, each TUR-E0719:
  a sum place, an optional container place, a deep sum place and a struct
  place's sum field into a `^mut` Vec global; a binder pushed into a local
  Vec; and a new node over the binder into another global, into a local Vec
  and as a struct global's field. The pre-fix compiler accepted all eight
  without a diagnostic.
- `owned-csum-param-node-over-binder` (leak-checked) covers a callee that keeps
  a new node over its parameter's binder on one path, in a `^mut` global Vec,
  and callees that push such a node into a local Vec. Before the fix it leaked
  4696 B in 183 allocations; now it is clean. Some of its callees hold their
  `match` as a statement of the body, or under the body's `let`. The callee
  frees those since the same change, a fix to the leak report
  [sum-with-container-arm-node-never-freed](../reported/sum-with-container-arm-node-never-freed.md)
  that this one was found under.

The fix also keeps two forms the pre-fix compiler accepted for the wrong
reason. A deep sum place's pop in the arm of its own `match`, `(match gl (Cons
v r) (do (set! gl r) 1) ..)`, and a struct global's deep sum field popped the
same way, `(match (.l g) (Cons xs r) (set! g (S 0 r)))`, put a part of the
place's own old value back in it. The value check took that binder for a
local (`ov_local_shares` has no answer for a binder). It now names a binder
whose `match` roots at the place itself as a part of it (`ov_ds_binder_of_g`),
and refuses a binder of any other global (fixture
`owned-struct-dsum-field-leaks`).
