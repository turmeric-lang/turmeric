# struct-sum-field-handed-out-leaks

Severity: low (a leak under `--enable=owned-containers`, never an early
free). A struct whose field is a by-value sum of containers,
`(defstruct H [r : (Result (Vec int) cstr) n : int])`, is dropped as a local
bound fresh, owned as a container element, freed when a fresh one is passed
straight to a reader or read for one field (fixture
`owned-struct-result-field`), handed out whole by an early `return` (fixture
`owned-struct-early-return`), and its sum field handed out per leaf or per
`return` is a fresh source (fixture `owned-struct-sum-field-handed-out`).
A local moved into a function that hands it back and read there, `(rl (.r
(keep-h h)))`, is freed since 2026-12-06 (fixture
`owned-struct-moved-into-rebuild-read`). Two shapes still leak a container.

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

Under `--enable=owned-containers` with the leak check, the last two lines
leak the Vec they build (the first no longer does):

- `(rl (.r (keep-h h)))` -- fixed. The local is moved into `keep-h`, which
  hands it back, and the struct it returns was a temporary nobody owned: the
  local's facts (`owned_whole_xfer`) are known only once its `let` is
  finished, after the call's argument hoist had declined the read. The
  `let` now runs that hoist again (`ov_xfer_into_read`,
  `src/compiler/elab_owned.c`) when the local is named once in its scope,
  under no loop, lambda, handler or deferred form; on one arm of an `if`
  or `match`, the arms that never name it drop it whole first (fixture
  `owned-struct-handed-on-one-arm`). Still leaking, by design: the same
  read under a loop or a lambda, or beside a view of the local held across
  it (`a (.xs b)`).
- `(hm)`: a match binder of the field handed out as the function's value
  is no fresh source -- only the field itself, per leaf or per `return`, is.
- `opt-elem`: `(Option (Result (Vec int) cstr))` is no element kind -- the
  Option's payload is a by-value sum of containers, neither a glued sum nor
  a container the optional-container kind covers -- so the element's Vec
  is never freed.

## Fix directions

1. A match binder of the field's arm payload, handed out: fresh where the
   field is, with the field's other arms dropped (as a sum local's binder
   hand-off is).
2. Admit an `(Option S)` whose payload is an `ov_vcsum_elem` sum as an
   element kind: kind-5 glue over the Some's payload box.

Found finishing the struct-with-a-`(Result C E)`-field element kind
(owned-containers-plan P7, 2026-12-06).
