# struct-sum-field-handed-out-leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/struct-sum-field-handed-out-leaks.0.tur` leaks 248 B with no flag, leaks 136 B with `owned-containers` and leaks 136 B with `owned-sig` (which says TUR-W0731). Of the 6 fixtures this report names, built with `owned-sig` and none of their own flags: 5 run clean, 1 are refused. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh struct-sum-field-handed-out-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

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
`owned-struct-moved-into-rebuild-read`), and a match binder of the field
handed out as the function's value, `(match (.r h) (Ok v) v (Err e)
(vec-new))`, since 2026-12-11 (fixture
`owned-struct-sum-field-binder-handed-out`). One shape still leaks a
container.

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

Under `--enable=owned-containers` with the leak check, the last line leaks
the Vec it builds (the first two no longer do):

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
- `(hm)` -- fixed 2026-12-11. A leaf that is the container binder of an arm
  of a `match` on the field -- the arm's only part that owns anything --
  hands the field on: the local's scope drops the field on the other leaves
  (`ov_sv_hand_leaves`), and the function's value is fresh where the field
  is (`ov_let_leaves_yield_fresh`, `ov_sum_binder_scrutinee`,
  `src/compiler/elab_owned.c`).
- `opt-elem`: `(Option (Result (Vec int) cstr))` is no element kind -- the
  Option's payload is a by-value sum of containers, neither a glued sum nor
  a container the optional-container kind covers -- so the element's Vec
  is never freed.

## Fix directions

1. (done: the `hm` shape.)
2. Admit an `(Option S)` whose payload is an `ov_vcsum_elem` sum as an
   element kind: kind-5 glue over the Some's payload box.

   Tried 2026-12-16 as an element-only kind (`ov_optvc_elem`, added to
   `ov_glue_type`, the element-kind lists, `ov_match_on_node`, and the glue
   dispatch recursing into the inline sum under `Some`). The glue half works:
   `opt-elem` and a Vec of `(some (mk k))`, `(none)` and a `vec-set!` free
   every container (16800 B -> 1176 B over the probe, the rest being a
   take's). It was reverted because the kind brings refusals with it that
   the rest of the pass cannot yet answer:
   - `(ko (vec-get w 0))`, a borrowed read handed to a by-value reader of
     the Option, is refused (TUR-E0720). No lend fact is inferred for an
     `(Option S)` parameter (`ov_param_candidate`), and inferring one needs
     the scope walk to take a `Some` binder of a container sum for the
     handle. Without that, a callee that stores the binder would read as a
     lender, which is a double free.
   - `(vec-push! w (some r))` over a sum local `r` would have to be refused
     or proved a move through the constructor.
   - A take, `(match (vec-pop! w) (Some r) (rl r) ..)`, still leaks the
     inner Vec: nothing drops the binder of a fresh Option of a container
     sum.

Found finishing the struct-with-a-`(Result C E)`-field element kind
(owned-containers-plan P7, 2026-12-06).
