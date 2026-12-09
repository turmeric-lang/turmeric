# An element read of a container built right there was freed before the reader ran

**Resolved 2026-12-05** on `claude/friendly-cannon-u0go5s`.
**Severity: high under `--enable=owned-containers` (use-after-free).** The
default build was not affected: nothing frees the container there.

## Repro

```turmeric
(defdata Box (B (fn [int] int)) (E))
(defn run-box [^borrow x : Box] : int (match x (B h) (h 1) (E) 0))
(defn mk [k : int] : Box (B (fn [x : int] : int (+ x k))))
(defn main [] : int
  (println (run-box (vec-get (vec-of (mk 7)) 0)))
  0)
```

Built with `--enable=owned-containers` this was a heap-use-after-free in
`run-box`: it called a closure that had already been freed. `--interpret`
refused the same program with TUR-E0720 ("this read is lent to a call that is
also handed its container ..."), so the engines disagreed as well.

## Root cause

The flag's argument hoist (`elab_owned_hoist_fresh_args`,
`src/compiler/elab_owned.c`) binds a fresh container handed to a callee that
lends it, and frees it once the call returns. For `vec-get` that is right
when the element owns nothing (an `int` is copied out). An element that owns
something -- a closure sum, a struct of closures or of containers -- is copied
out by value, but what it owns is still the container's, so freeing the
container left the value it handed to `run-box` pointing at freed closures. A
container-typed result was already kept back from the hoist; a closure-bearing
one was not.

The interpreter has no hoist, so it reached the R2 check instead, which asks
whether the call the read is lent to (`run-box`, which calls a function
value) may drop one of the container's elements. For a container nobody can
name, it cannot.

## Fix

- The hoist leaves a fresh container argument alone when the call's value may
  own something (`!ov_owns_nothing`) and the container's elements (or a map's
  keys) own something. The container then leaks, as it did before the flag,
  rather than being freed under the value read out of it.

  As first landed (5ad2433d) the guard also caught two shapes that are no
  element read, and fifteen leak-checked fixtures leaked: an open element
  type (the `V` of `(map-assoc (map-new) 1 2)`'s `(map-new)`, which
  `ov_drop_eligible` already counts as owning nothing; and a Set's unset key
  type), and a persistent rebuild whose value is the container's own kind,
  `(map-assoc (map-assoc (map-new) 0 (mk 3)) 1 (mk 4))`, which shares the
  argument's nodes by count. Both are freed as before since 2026-12-06; a call
  whose value is the container's kind still counts as a read when an element
  is of that kind too (a Map of Maps).
- `ov_lent_read_ok` lets a read of a container built right there and named by
  nothing pass (`ov_unreached_temp`): a fresh call's value, or `vec-of`'s
  `let` expansion, whose local is named only as the container its `vec-push*`
  calls fill. Its elements were made before it was, so no closure among them
  captured it. Both engines now accept the program and print the same output.

Fixture `owned-element-read-of-fresh-temp-container` (both engines; a Box, a
struct of a Vec, a struct with a closure field, a reader through a function
value, a `match` on the read).

## Left

The container and its elements leak in these shapes (368 B in the fixture).
Freeing them needs the reader's value bound first and the container freed
after it, which the hoist does not do for a value that may own something.
