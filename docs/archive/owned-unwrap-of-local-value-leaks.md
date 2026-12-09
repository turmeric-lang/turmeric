# owned-unwrap-of-local-value-leaks

Severity: low (a leak under `--enable=owned-containers`, and a false
TUR-E0719). Found and resolved 2026-12-06.

A function whose value is the payload of a fresh `(Option (Vec int))` local
of its own `let` was not known to return a fresh container:

```turmeric
(defn maybe [n : int] : (Option (Vec int))
  (if (< n 0) (None) (Some (vec-of n n))))

(defn f [n : int] : (Vec int)
  (let [o (maybe n)]
    (unwrap o)))

(defn main [] : int
  (println (vec-len (f 3)))          ; the Vec f returns leaked
  (let [out (vec-new)]
    (vec-push! out (f 3))            ; TUR-E0719: not known to be fresh
    (vec-len out)))
```

`o` is rightly not dropped -- its payload is the value -- so the container
belonged to the caller, which did not know it. The `if` form, `(if (some? o)
(unwrap o) (vec-new))`, was already fresh (`ov_let_leaves_yield_fresh`).

## Cause

`ov_let_yields_fresh` (`src/compiler/elab_owned.c`) knew a `let` whose value
is one of its container locals, but not one whose value is `(unwrap o)` of
an optional container local -- on the niche the payload is `o`'s own word,
so the value is `o` handed on whole.

## Resolution

A value that is the payload take of an optional container local of the `let`
(`ov_payload_take_var`, naming the local nowhere else: `ov_payload_hand_leaf`)
is treated as that local: its init must be fresh as an optional container
(`ov_optc_fresh`), and its scope walk, with the value free, must find it only
lent. A carrier sum's payload, `(ok-val r)`, followed in
[owned-ok-val-of-result-local-leaks](owned-ok-val-of-result-local-leaks.md),
which also made `(if c (unwrap o) (unwrap o))` fresh.

Still leaking: a local captured by a lambda before its payload is the value,
and a rename of the local before the take.

Fixture: `owned-unwrap-of-local-value` (`requires.leak-check`).
