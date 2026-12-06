# owned-struct-place-binder-moved

Severity: high (heap use after free under `--enable=owned-containers`, no
diagnostic). Found and resolved 2026-12-06.

A `match` binder of a `^mut` struct global matched whole was let into an
owner:

```turmeric
(defstruct P [xs : (Vec int) k : int])
(def ^mut p2 : P (P (vec-of 1 2) 3))
(def ^mut gv : (Vec int) (vec-new))

(defn stash [] : int
  (match p2
    (P xs k) (do (set! gv xs) k)))   ; gv now owns p2's xs

(defn main [] : int
  (println (stash))
  (set! gv (vec-of 7))               ; frees p2's xs
  (println (vec-len (.xs p2)))       ; heap-use-after-free
  0)
```

So was `(vec-push! keep xs)`. The same program with `p2` declared without
`^mut` was refused (TUR-E0719, "it is bound by a `match` on a global's
value"), until such a global became a place the same day
([owned-non-mut-global-container-elements-untracked](owned-non-mut-global-container-elements-untracked.md)).
After that it compiled too.

## Cause

`ov_binder_shares` (`src/compiler/elab_owned.c`) answers why a binder cannot
be moved into an owner. It let every place's binder through, as the place
check's (R2) to refuse as a kept view. But the place walk (`ov_gp_walk`)
takes a binder for its place only for a sum place, an optional container
place, and a struct place's optional container or carrier sum field. A
struct place matched whole binds a view R2 never sees.

## Resolution

`ov_binder_shares` lets a place's binder through only where the place walk
follows it. A struct place matched whole, or through any other field, is a
global's value, refused as before.

Fixtures: `errors/owned-mut-struct-place-binder-moved` (the `^mut` program
above and a push); `errors/owned-global-part-taken-by-callee` covers the
global without `^mut`.
