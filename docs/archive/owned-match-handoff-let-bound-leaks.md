# owned-match-handoff-let-bound-leaks

> Status: **resolved 2026-12-16.** Fixture
> `tests/fixtures/owned-match-handoff-let-bound` (flag on, leak-checked)
> covers each shape below. See "Resolution" at the end.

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

## Root cause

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

## Resolution

Three pieces, all under `--enable=owned-containers`:

- **The default local `d`** (`src/compiler/elab_owned.c`,
  `ov_cond_alias_other`). The scope walk already followed a later binding
  whose init is an `if` with one branch the handle, `v (if c d (vec-new))`.
  That binding is "the handle on some paths". `d` is then dropped at the
  scope's end, and `v` only where a fresh branch ran. A `match` was not
  read that way. It is now, when neither its scrutinee nor any guard names
  the handle, so no arm binder is part of it. A branch that `o`'s take
  hand-off has given its drop, `(do d DROP-o)`, is read through
  (`ov_cond_branch`).
- **The bound value `v`** (`ov_mixed_leaves`). In a `match` whose
  scrutinee is a take hand-off local, an arm that hands on its binder,
  `(Some w) w`, is a fresh leaf (`ov_arm_value_fresh`). So `v` gets the
  flag-guarded drop that frees the payload only on that arm. The binder
  read alone, outside its arm, did not count as fresh.
- **`unwrap-or` positions** (`src/compiler/elab_forms.c`, the let
  pre-rewrite).
  - A binding `v (unwrap-or o D)`, with `o` bound earlier in the same
    vector or a call, is spliced in as the match shape:
    `__ov_uwd_N D v (match o (Some x) x (None) __ov_uwd_N)`. This is the
    rewrite that already ran on a tail `unwrap-or`, now limited to the
    bindings ahead of `v` (`elab_owned_unwrap_or_rewrite_at`).
  - `(unwrap-or o D)` as an argument of the `let`'s one body form, a call
    of a global function with only atoms ahead of it, is bound in the
    vector first.
  - `(let [.. v (match ..)] v)` is folded to `(let [..] (match ..))`, the
    tail shape the conditional hand-off settles.

Not covered: an `unwrap-or` over an `o` bound by an enclosing `let`, nested
below that `let`'s tail call. Example:
`(let [o (maybe-vec n)] (vec-len (let [v (unwrap-or o (dflt))] v)))`. The
inner scope is settled before the outer one knows `o`'s hand-off, so it
still leaks. The splice is limited to an `o` in its own vector for that
reason: over an outer `o` it leaked more, not less.
