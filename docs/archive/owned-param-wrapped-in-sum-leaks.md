# owned-param-wrapped-in-sum-leaks

Severity: medium (a leak on every call under `--enable=owned-containers`, and a
false TUR-E0719 on a push of the payload, on both engines). Found probing a
realistic graph program and resolved 2026-12-06.

A function whose value wraps its container parameter in an `Option`, a `Result`
or a defdata of containers was not known to return a fresh value, even when the
argument it was handed was fresh:

```turmeric
(defn parse-edges [spec : (Vec int)] : (Result (Vec int) cstr)
  (if (= (mod (vec-len spec) 2) 1)
    (Err "odd edge list")
    (Ok spec)))

(defn count-edges [n : int] : int
  (match (parse-edges (vec-of 1 2 n n))   ; the Vec leaked on every call
    (Ok es) (/ (vec-len es) 2)
    (Err e) -1))

(defn wrap-opt [v : (Vec int)] : (Option (Vec int))
  (Some v))

(defn main [] : int
  (let [out (vec-new)]
    (vec-push! out (unwrap (wrap-opt (vec-of 1 2 3))))   ; TUR-E0719
    (vec-len out)))
```

The caller handed the container over (the parameter is not lent: the value
holds it), and the value came back unowned. Neither side freed it.

## Cause

`ov_optc_fresh` and `ov_csum_fresh` (`src/compiler/elab_owned.c`) take a call
for fresh only through `owned_returns_fresh_sum`, which a function earns by
building its value from nothing. The deep sum and the struct of containers
already had a second fact for this shape, `owned_sum_param_mask`: a value
built over container parameters is fresh where the arguments there are. The
optional container and the carrier sum had no such fact.

## Resolution

A new fact, `owned_wrap_param_mask` (`src/compiler/expr.h`), set by
`ov_wrap_param_mask` for a function that returns an optional container or a
carrier sum and is not fresh on its own. Its candidates are the container
parameters that are not lent, that each leaf of the body takes at most once,
and that are otherwise only lent (`ov_p_into_value`). The mask holds if the body
is fresh with those parameters taken for fresh. It is inferred only over
callees whose facts are final, and is part of the facts a cycle's
re-inference compares.

A call of such a function whose arguments there are fresh
(`ov_wrap_args_fresh`) is then fresh to `ov_optc_fresh` and `ov_csum_fresh`.
That covers the match-scrutinee binding, the local's drop, the push and a
caller's own freshness, `(defn three [n] (wrap (vec-of n n n)))`. A call of one
inside another such function's leaf counts as the parameter moving into the
value (`ov_p_leaf`), so a wrapper of a wrapper is one too.

The argument on a path that does not wrap it (`parse-edges`'s `Err` arm) is
freed by the caller since 2026-12-09.

- `elab_owned_hoist_fresh_args` binds the fresh argument and the call's value.
- After the call, it frees the argument unless the value's live constructor
  holds it: `ov_wrap_guard_drop` builds a match whose arms compare by word
  (`ov_guard_unless_same`).
- It does this only over final facts, and only for a value whose fields are
  the argument's type or cannot hold a container (`ov_wrap_res_def`).

Still leaking, safely (open:
[owned-param-wrapped-in-sum-other-path-leaks](../reported/owned-param-wrapped-in-sum-other-path-leaks.md)):

- a local, not a fresh value, handed in;
- a value that holds the container inside a struct;
- a callee in a cycle.

Fixtures: `owned-param-wrapped-in-sum` and
`owned-param-wrapped-in-sum-other-path` (both `requires.leak-check`).
