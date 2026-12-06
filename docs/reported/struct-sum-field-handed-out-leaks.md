# struct-sum-field-handed-out-leaks

Severity: low (a leak under `--enable=owned-containers`, never an early
free). A struct whose field is a by-value sum of containers,
`(defstruct H [r : (Result (Vec int) cstr) n : int])`, is dropped as a local
bound fresh, owned as a container element, freed when a fresh one is passed
straight to a reader or read for one field (fixture
`owned-struct-result-field`), and handed out whole by an early `return`
(fixture `owned-struct-early-return`). Three shapes still leak a container.

## Repro

```turmeric
(defstruct H [r : (Result (Vec int) cstr) n : int])
(defn rl [r : (Result (Vec int) cstr)] : int
  (match r (Ok v) (vec-len v) (Err e) -1))
(defn mk [n : int] : (Result (Vec int) cstr)
  (if (> n 0) (ok (vec-of n n)) (err "z")))
(defn mkh [n : int] : H (H (mk n) n))
(defn keep-h [h : H] : H h)
(defn hb [d : bool] : (Result (Vec int) cstr)
  (let [h (H (mk 2) 7)] (if d (.r h) (mk 1))))
(defn opt-elem [] : int
  (let [w : (Vec (Option (Result (Vec int) cstr))) (vec-new)]
    (vec-push! w (some (mk 3)))
    (match (vec-get w 0) (Some r) (rl r) (None) 0)))
(defn main [] : int
  (println (let [h (mkh 3)] (rl (.r (keep-h h)))))
  (println (rl (hb true)))
  (println (opt-elem))
  0)
```

Under `--enable=owned-containers` with the leak check, each line leaks the
Vec it builds:

- `(rl (.r (keep-h h)))`: the local is moved into `keep-h`, which hands it
  back; the struct it returns is a temporary nobody owns. A plain
  container field leaks the same way.
- `(rl (hb true))`: a function whose value (or `return`) hands out the sum
  or optional-container FIELD of a fresh struct local is no fresh sum
  source -- `ov_csum_let_field_returned` reads a `let` whose value is the
  field itself, not each leaf of an `if`, nor a `return` -- so the caller
  frees neither arm. (The local's own drops are right: the field is dropped
  on the arm that does not hand it.)
- `opt-elem`: `(Option (Result (Vec int) cstr))` is no element kind -- the
  Option's payload is a by-value sum of containers, neither a glued sum nor
  a container the optional-container kind covers -- so the element's Vec
  is never freed.

## Fix directions

1. A call that returns its by-value struct parameter is fresh where its
   argument is (`owned_vec_returns_param_mask` for a struct).
2. Read a sum field handed out per leaf and per `return` as the container
   field is (`ov_field_returned_fresh`, `ov_let_leaves_yield_fresh`), with
   `ov_csum_fresh` / `ov_optc_fresh` in place of `ov_fresh`.
3. Admit an `(Option S)` whose payload is an `ov_vcsum_elem` sum as an
   element kind: kind-5 glue over the Some's payload box.

Found finishing the struct-with-a-`(Result C E)`-field element kind
(owned-containers-plan P7, 2026-12-06).
