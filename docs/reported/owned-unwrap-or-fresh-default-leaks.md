# owned-unwrap-or-fresh-default-leaks

Severity: low (a leak under `--enable=owned-containers`, never an early
free). Filed 2026-12-06.

`(unwrap-or o d)` over an `(Option (Vec int))` and a fresh default leaks a
container on every call: the default when `o` is `Some`, and the value when
`o` is `None`.

```turmeric
(defn maybe [n : int] : (Option (Vec int))
  (if (< n 0) (None) (Some (vec-of n n))))

(defn f [n : int] : int
  (let [o (maybe n)
        v (unwrap-or o (vec-new))]   ; (vec-new) leaks when o is Some,
    (vec-len v)))                    ; and v leaks when o is None

(defn g [n : int] : (Vec int)
  (unwrap-or (maybe n) (vec-new)))   ; the caller frees neither
```

The same program written `(if (some? o) (unwrap o) (vec-new))` is leak-free
([owned-get-or-default-arm-local-leaks](../archive/owned-get-or-default-arm-local-leaks.md)).

## Cause

`unwrap-or` (`stdlib/option.tur`) is generic: `(match o (Some v) v (None)
dflt)`. Its value is the payload of its first argument on one path and its
second argument on the other. The owned facts have a mask for each half --
`owned_returns_payload_mask` (`unwrap`, `ok-val`) and
`owned_vec_returns_param_mask` with `owned_vec_returns_fresh_or_param` (a
parameter or a fresh container) -- but nothing for "the payload of one
parameter or another parameter". So the call is neither, and its value is
treated as a view: `o` is dropped by its scope (right when `o` is `Some`,
since `v` is its payload), `v` never, and the hoisted default never.

## Fix directions

- A fact for the pair: the value is the payload of parameter `i` or
  parameter `j`. A caller then drops the default argument where its word
  differs from the value (`ov_guard_unless_same`, as
  owned-result-of-local-argument-leaks does), and a local bound to the value
  where its word differs from the Option's payload. Passing a fresh Option
  straight in, `(unwrap-or (maybe n) d)`, makes the value fresh.
- Not a caller-side rewrite to the `if` form: `unwrap-or` evaluates its
  default eagerly, and the `if` would not.
