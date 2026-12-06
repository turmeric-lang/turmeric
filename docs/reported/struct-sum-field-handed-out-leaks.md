# struct-sum-field-handed-out-leaks

Severity: low (a leak under `--enable=owned-containers`, never an early
free). A struct whose field is a by-value sum of containers,
`(defstruct H [r : (Result (Vec int) cstr) n : int])`, is dropped as a local
bound fresh, owned as a container element, freed when a fresh one is passed
straight to a reader or read for one field (fixture
`owned-struct-result-field`), handed out whole by an early `return` (fixture
`owned-struct-early-return`), and its sum field handed out per leaf or per
`return` is a fresh source (fixture `owned-struct-sum-field-handed-out`).
Three shapes still leak a container.

## Repro

```turmeric
(defstruct H [r : (Result (Vec int) cstr) n : int])
(defn rl [r : (Result (Vec int) cstr)] : int
  (match r (Ok v) (vec-len v) (Err e) -1))
(defn mk [n : int] : (Result (Vec int) cstr)
  (if (> n 0) (ok (vec-of n n)) (err "z")))
(defn keep-h [h : H] : H h)
(defn hm [] : (Vec int)
  (let [h (H (mk 2) 7)] (match (.r h) (Ok v) v (Err e) (vec-new))))
(defn opt-elem [] : int
  (let [w : (Vec (Option (Result (Vec int) cstr))) (vec-new)]
    (vec-push! w (some (mk 3)))
    (match (vec-get w 0) (Some r) (rl r) (None) 0)))
(defn main [] : int
  (println (let [h (H (mk 2) 1)] (rl (.r (keep-h h)))))
  (println (vec-len (hm)))
  (println (opt-elem))
  0)
```

Under `--enable=owned-containers` with the leak check, each line leaks the
Vec it builds:

- `(rl (.r (keep-h h)))`: the local is moved into `keep-h`, which hands it
  back; the struct it returns is a temporary nobody owns. A plain container
  field leaks the same way, `(vec-len (.xs (keep-b b)))`. The local's facts
  (`owned_whole_xfer`) are known only once its `let` is finished, after the
  call's argument hoist has already declined the read. A fresh constructor
  argument, `(keep-h (H (mk 2) 1))`, and a `let` binding of the call's
  value, `(let [c (keep-h h)] ...)`, are freed.
- `(hm)`: a match binder of the field handed out as the function's value
  is no fresh source -- only the field itself, per leaf or per `return`, is.
- `opt-elem`: `(Option (Result (Vec int) cstr))` is no element kind -- the
  Option's payload is a by-value sum of containers, neither a glued sum nor
  a container the optional-container kind covers -- so the element's Vec
  is never freed.

## Fix directions

1. A local moved whole into a rebuild call whose value is read for a field:
   once the local's `let` proves the local fresh and handed only there
   (as `ov_struct_whole_xfer` does for a successor binding), re-run the
   argument hoist of the call that reads the field, so it binds the
   temporary and frees what the read does not take. A view of the local's
   containers held past the call (`a (.xs b)`), a loop or a lambda around
   the call must keep it declined: the hoist frees right after the call.
2. A match binder of the field's arm payload, handed out: fresh where the
   field is, with the field's other arms dropped (as a sum local's binder
   hand-off is).
3. Admit an `(Option S)` whose payload is an `ov_vcsum_elem` sum as an
   element kind: kind-5 glue over the Some's payload box.

Found finishing the struct-with-a-`(Result C E)`-field element kind
(owned-containers-plan P7, 2026-12-06).
