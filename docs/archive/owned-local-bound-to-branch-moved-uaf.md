# owned-local-bound-to-branch-moved-uaf

Severity: high (use after free under `--enable=owned-containers`; no error).
Found and resolved 2026-12-06.

A local bound to an `if` or a `match` that may pick a parameter, a global's
value or another local could be moved into an owner. The owner then freed
what the caller, the global or the other local still held.

## Repro

```turmeric
(def g : (Vec int) (vec-of 9 9))

;; 1. a parameter on one branch: the caller's `k` is freed with `out`
(defn keep-or-fresh [n : int keep : (Vec int)] : int
  (let [out : (Vec (Vec int)) (vec-new)
        o                     (if (> n 0) (vec-of n) keep)]
    (vec-push! out o)
    (vec-len out)))

;; 2. a global's value on one arm: `g` is freed with `out`
(defn global-or-fresh [n : int] : int
  (let [out : (Vec (Vec int)) (vec-new)
        o                     (match n 0 g _ (vec-of n))]
    (vec-push! out o)
    (vec-len out)))

;; 3. a local on one branch: `a` is read after `out` freed it
(defn local-read-after [n : int] : int
  (let [a (vec-of 1 2)]
    (let [out : (Vec (Vec int)) (vec-new)
          o                     (if (> n 0) a (vec-of 3))]
      (vec-push! out o)
      (vec-len out))
    (vec-len a)))

(defn main [] : int
  (let [k (vec-of 5)]
    (println (keep-or-fresh -3 k))
    (println (vec-len k)))      ; heap-use-after-free
  (println (global-or-fresh 0))
  (println (vec-len g))         ; heap-use-after-free
  (println (local-read-after 3)) ; heap-use-after-free
  0)
```

The same value written straight into the push, `(vec-push! out (if (> n 0)
(vec-of n) keep))`, was refused (TUR-E0719), and so was a `let` alias of a
global, `(let [o g] ..)`.

## Cause

R1 asks `ov_local_shares` (`src/compiler/elab_owned.c`) whether a local it is
about to move belongs to someone else. That function read the local's
initializer for a variable, a field, an element read or a call, but not for
a branch. An `if`, a `match`, a `do` or a `let` there answered "owned here",
so the local moved, and nothing else learned that the value it held had moved
too. A parameter on a branch was not consumed, a global kept its value, and
a local on a branch stayed live.

## Resolution

- `ov_local_shares` takes a branching initializer leaf by leaf
  (`ov_cond_leaf_shares`, `ov_leaf_shares`). A leaf that may be a parameter,
  a global's value, a borrowed view, an element read or a field is refused,
  with a message that names the branch. A leaf that leaves (`return`, a
  panic) holds nothing. A constructor's parts are leaves too. A `match`
  binder leaf follows its scrutinee's own rule, so the arm that hands out a
  parameter's payload is still that parameter's take.
- When such a local moves, every local leaf moves with it
  (`ov_cond_leaves_move`). R1 and a global's `set!` both do this. A later
  read of one is TUR-E0005. Its own drop gives way, so a leaf the branch did
  not pick leaks, safely.

Fixtures: `errors/owned-local-bound-to-branch-shared` (the three shapes above,
on both engines) and `owned-local-bound-to-branch` (a local, a constructor
over a local, and a local's or a parameter's payload, each on one branch).

## Still open

The leaf a branch did not pick leaks. Dropping it on the paths that did not
pick it would need a per-path flag, as the get-or-default local has.
