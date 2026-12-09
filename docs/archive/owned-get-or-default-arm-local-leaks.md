# owned-get-or-default-arm-local-leaks

Severity: medium (a leak under `--enable=owned-containers`, no unsafety).
Found and resolved 2026-12-06.

A get-or-default `let` local whose non-default branch is another local of
the same scope -- a container local, or the payload of an `(Option C)` local
-- never dropped that other local:

```turmeric
(defn f [n : int] : int
  (let [o (maybe n)                              ; (Option (Vec int))
        v (if (some? o) (unwrap o) (vec-new))]
    (vec-len v)))                                ; o's payload leaks

(defn g [c : bool] : int
  (let [a (vec-of 1 2)
        v (if c a (vec-new))]
    (vec-len v)))                                ; a leaks on both paths
```

`v` itself was handled since
[owned-get-or-default-local-leaks](owned-get-or-default-local-leaks.md): its
drop runs only where the fresh branch ran. But `a` (or `o`) leaked: its scope
walk saw `v`'s `if` as a value that may be `a`, kept by `v`, an escape. With
both branches the local -- `(if c a a)`, `(if c (unwrap o) (unwrap o))` -- the
walk already followed `v` as `a` (`ov_cond_alias`). Two locals,
`(if c a b)`, leaked both.

## Cause

`ov_cond_alias` (`src/compiler/elab_owned.c`) accepted an `if` only when
every branch that does not leave is the handle, or a call that may hand it
back. A fresh default, or another local's container, failed it, and the
`if` was walked as a value position that keeps the handle.

## Resolution

`ov_cond_alias_other` also accepts, for a non-`^mut` local bound to the `if`
(in the scope's later bindings and in a nested `let`), a branch that does not
name the handle at all. The local is then the handle on some paths only, and
the walk follows it as the handle -- the conservative reading: a move, a
return, a capture that outlives the scope, or an explicit free of it is one
of the handle's, which keeps the handle undropped (a leak, as before). Its
own drop runs only where a fresh branch ran (`ov_mixed_leaves`' flag), so it
never frees the handle. A branch that names the handle and that `ov_fresh`
calls fresh is refused, so the flag is never set where the value may be the
handle.

Still leaking: the fresh default of an element type that owns something,
`(Vec (Vec int))`, whose local takes no flag drop.

Fixture: `owned-get-or-default-arm-local` (`requires.leak-check`) -- an
Option payload, a container local, two locals, an identity call, nested
defaults, a write through the `if`'s local, an inner `let`, a lambda called
in scope, and element reads of a `Vec` of `Vec`s.
