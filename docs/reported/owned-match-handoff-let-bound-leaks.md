# owned-match-handoff-let-bound-leaks

Severity: low (a leak of one container per call, under
`--enable=owned-containers` only). An optional container is unwrapped with
a default that is not freshly built in place. If the result is bound by a
`let` vector binding, the container that is not chosen is never freed,
whether it is the Option's payload or the default. This happens with
`(unwrap-or o (dflt))` and with the `match` it is rewritten to.

When the same expression is the `let`'s tail, it is clean
(`owned-unwrap-or-any-default`). It is also clean as a call argument when
`o` is a fresh call. With `o` a local, the argument form
`(let [o (maybe-vec n)] (vec-len (unwrap-or o (dflt))))` leaks the default
on the `None` path (56 B). A default built in place, such as
`(vec-new)` or `(vec-of 1 2)`, is clean in every position.

## Repro

```turmeric
(defn maybe-vec [n : int] : (Option (Vec int))
  (if (< n 0) (None) (Some (vec-of n n))))
(defn dflt [] : (Vec int) (vec-of 1 2 3))
(defn vec-local [n : int] : int
  (let [o (maybe-vec n)
        v (unwrap-or o (dflt))]
    (vec-len v)))
(defn main [] : int
  (println (vec-local 2))
  (println (vec-local -2))
  0)
```

`tur emit-c --enable=owned-containers`, built with ASan, leaks 56 B on each
path. The hand-written form leaks too:

```turmeric
(let [o (maybe-vec n)
      d (dflt)
      v (match o (Some w) w (None) d)]
  (vec-len v))
```

On the `Some` path it leaks 112 B: both the payload and the default.

The leak was the same before and after
`unwrap-or-rewrite-not-gated-on-type`; that fix did not cause it.

## Root cause (not yet traced)

The owned pass's conditional hand-off (`ov_cond_handoff`, the `match`
whose arms hand on the payload or the default local) settles a value that
is a `let`'s tail or a call argument. It does not settle one bound to a
`let` vector name, whose scope then has to drop whichever half the arm did
not take. Start in `src/compiler/elab_owned.c` at `ov_scope_drops`, at how a
binding whose init is a `match` over an owned local is classified.

## Fix directions

- Treat `v (match o (Some w) w (None) d)` like the tail case: `v` owns the
  value, `o` is consumed, and `d` is dropped on the arms that do not hand
  it on.
- Or have the let pre-rewrite (`elab_forms.c`, the unwrap-or block ahead of
  the nested-let merge) lift such a binding into a nested `let` whose tail is
  the `unwrap-or`, a shape that is already clean.
