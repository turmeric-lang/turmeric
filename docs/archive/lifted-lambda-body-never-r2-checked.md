# lifted-lambda-body-never-r2-checked

Severity: high (use after free under `--enable=owned-containers`, compiled
without a diagnostic). Found and resolved 2026-12-06.

A lambda that captures nothing is lifted out of the function it is written
in, to a file-scope `__fn_N`. The owned pass's R2 check -- a borrowed read
must not be used after its container dropped or replaced the element -- ran
over each `defn` body and over each capturing lambda's body, but never over
a lifted one. A read held across a replace inside such a lambda compiled and
read freed memory.

## Repro

```turmeric
(defn f [n : int] : int
  (let [g (fn [k : int] : int
            (let [vv (vec-of (vec-of 1 2 k) (vec-of 3))]
              (let [r (vec-get vv 0)]
                (vec-set! vv 0 (vec-of 9))
                (vec-len r))))]
    (g n)))

(defn main [] : int
  (println (f 4))
  0)
```

Under `--enable=owned-containers` this built and printed whatever the freed
`(vec-of 1 2 k)` storage held. The same body written in a `defn` is
TUR-E0720.

## Cause

The R2 walk reached a lambda body through its enclosing function's walk.
`elab_fn_impl` (`src/compiler/elab_fns.c`) registers a non-capturing
lambda's body as its own file-scope `EX_FN_DEF` and leaves only a reference
to `__fn_N` at the lambda's site, so the enclosing walk never saw the body,
and the function is not a user `defn` either.

## Resolution

`elab_fn_impl` now calls `elab_owned_check_lifted_lambda`
(`src/compiler/elab_owned.c`) on the body it lifts, which runs the R2 walk
over it with its parameters in scope. Fixture:
`errors/owned-lifted-lambda-read-after-replace` (TUR-E0720 on both engines).
