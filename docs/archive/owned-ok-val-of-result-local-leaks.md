# owned-ok-val-of-result-local-leaks

Severity: medium (a leak under `--enable=owned-containers`, and a false
TUR-E0719 on both engines -- on the interpreter for the Option form too).
Found and resolved 2026-12-06.

A function whose value hands out the payload of a fresh `(Result C E)` local
of its own `let` was not known to return a fresh container, and the local
was never dropped:

```turmeric
(defn parse [n : int] : (Result (Vec int) int)
  (if (< n 0) (Err n) (Ok (vec-of n n))))

(defn whole [n : int] : (Vec int)
  (let [r (parse n)]
    (ok-val r)))                          ; leaked; a push of it: TUR-E0719

(defn or-new [n : int] : (Vec int)
  (let [r (parse n)]
    (if (ok? r) (ok-val r) (vec-new))))   ; leaked; a push of it: TUR-E0719

(defn either [n : int] : (Vec int)
  (let [r (parse2 n)]                     ; (Result (Vec int) (Vec int))
    (if (ok? r) (ok-val r) (err-val r)))) ; leaked; a push of it: TUR-E0719

(defn early [n : int] : (Vec int)
  (let [r (parse2 n)]
    (when (ok? r) (return (ok-val r)))
    (err-val r)))                         ; leaked; a push of it: TUR-E0719
```

The Option forms of the first two, `(unwrap o)` and `(if (some? o) (unwrap
o) (vec-new))`, were fresh on the compiled engine
([owned-unwrap-of-local-value-leaks](owned-unwrap-of-local-value-leaks.md),
[owned-get-or-default-arm-local-leaks](owned-get-or-default-arm-local-leaks.md)),
but `(if c (unwrap o) (unwrap o))` was not, and under `--interpret` a push of
the get-or-default form was refused.

## Cause

Four gaps in `src/compiler/elab_owned.c`:

- **`ov_payload_hand_leaf` took an optional container only.** A carrier sum's
  payload take was left out because `(ok-val r)` of the other constructor
  leaves that constructor's payload behind -- but that is a leak on that one
  path, never a second owner, and leaving `r` undropped leaked on every path.
- **A local the value hands on on every leaf took no hand-off.**
  `ov_cond_handoff` wants a leaf to drop it at and `ov_ret_drops` a `return`
  that leaves without it; with neither, `owned_sum_handoff` was never set,
  so the leaves were not fresh to `ov_let_leaves_yield_fresh`.
- **The freshness walk took `(return r)` but not `(return (ok-val r))`.**
  (`g_ov_ret_free`; the return's own value is checked off its
  `owned_hands`.)
- **The interpreter decided none of the leaf hand-offs.** It builds no drops,
  so `ov_scope_drops`' interpreter branch mirrored the take hand-offs alone,
  and `owned_sum_handoff` stayed unset there.

## Resolution

- `ov_payload_hand_leaf` takes a carrier sum local too
  (`ov_payload_take_var` already limits it to one that is not a node); the
  value of `(let [r ..] (ok-val r))` is fresh where `r`'s init is
  (`ov_csum_fresh`, in `ov_let_yields_fresh`).
- `ov_every_leaf_hands`: a local the value hands on on every leaf, and that
  the walk (with the hand-offs exempt and no lend tentative) finds only lent,
  takes no drop and records the hand-off.
- The freshness walk takes a `return` of the payload as it takes one of the
  local.
- `g_ov_handoff_check_only`: the interpreter runs `ov_cond_handoff`,
  `ov_ret_drops` and `ov_every_leaf_hands` for the decision alone, so both
  engines read the same `owned_sum_handoff`.

Still leaking: an `Err` payload that owns something, on the path whose value
is `(ok-val r)` (the zero value); a rename of the local, `(let [r0 (parse n)
r r0] (ok-val r))`, on both forms; a struct-of-containers default, `(if (ok?
r) (ok-val r) (S (vec-new) 0))`, when the default is taken.

Fixture: `owned-ok-val-of-result-local` (`requires.leak-check`).
