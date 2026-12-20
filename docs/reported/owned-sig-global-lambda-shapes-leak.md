# owned-sig: globals holding lambdas that a `set!` still does not free

**Severity:** low (leak with a warning, `--enable=owned-sig` only; the base
compiler frees no global's replaced value at all). Filed 2026-12-20, run 37
of [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md).

Run 37 made a `set!` of a global free the lambdas the old value held: a sum
of a lambda, an `(Option (fn ...))` or `(Result (fn ...) E)`, a struct that
holds one, by value. Run 38 did the same for a `set!` of one field of a global
struct (probes `n322` to `n331`). Both do so only when no lambda can be
running from the global when it is replaced (the rule is in the plan). These shapes still
keep the old value and say so with `TUR-W0725`. Each is measured in a score
fixture; run them with `--enable=owned-sig` and LeakSanitizer.

## 1. A lambda that reassigns the global it is called through

`owned-global-closure-sums` (`act`; the 1304 B the fixture still leaks at
run 38), probes `n310`, `n316`, `n317`, `n318`.

```turmeric
(set! act (Run (fn [x : int] : int
                 (do (set! act (Run (fn [y : int] : int (* y k))))
                     (+ x k)))))
```

Freeing the old value at that `set!` would free the lambda that is running.
Any lambda that can reach a `set!` of the global (directly, through a
function it calls by name, or through any call by function value) keeps
the global's old values for the whole program (`gset_collect` in
`src/compiler/elab_ownsig.c`). `owned-containers` counts calls in progress
through the place and frees the value when the last one returns. The
owned-sig equivalent would be a count kept beside the global, raised around
a call through a value read out of it, and a `set!` that defers the free
while the count is non-zero.

## 2. A lambda behind a boxed constructor field

`owned-global-closure-struct-sums` (`cur : (Option Handler)`, `kit : Kit`,
and the field store `(set! (.kit held) ...)`, where `Handler` and `Pocket`
are structs holding a lambda).

`tracked` does not look through a field the sum boxes, so these globals are
not tracked at all, and the warning comes from the untracked-global branch
of `EX_SET` ("no free is built yet"). Tracking them would let the same free
apply.

## 3. `hub` in `owned-global-thread-local-sums` (not yet explained)

`(def ^mut ^thread-local hub : Hub ...)`, `Hub` a struct holding a `Box1`
that holds a lambda and a sum of vectors. It still warns "no free is built
yet". Its type looks like one the struct free covers (field kind 4, then
kind 5 for the lambda), so the cause is not known yet. Separately, its
thread exit does not free it (`TUR-W0728`).
