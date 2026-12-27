# owned-unwrap-or-fresh-default-leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/owned-unwrap-or-fresh-default-leaks.0.tur` leaks 376 B with no flag, runs clean with `owned-containers` and leaks 264 B with `owned-sig` (which says TUR-W0731); `tools/spike/reports/owned-unwrap-or-fresh-default-leaks.1.tur` leaks 168 B with no flag, leaks 56 B with `owned-containers` and is refused (TUR-E0724) with `owned-sig`. Of the 5 fixtures this report names, built with `owned-sig` and none of their own flags: 1 leak, 4 are refused. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh owned-unwrap-or-fresh-default-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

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

## Status (2026-12-11): narrowed

`f` and `g` above no longer leak. Under the flag, a call `(unwrap-or o D)`
whose default only builds a fresh container -- `(vec-new)`, `(mutmap-new)`,
`(map-new)`, `(set-new)`, `(vec-of <literals>)`, `[<literals>]` -- is
elaborated as `(match o (Some v) v (None) D)`
(`elab_owned_unwrap_or_rewrite`, `src/compiler/elab_owned.c`, called from
`elab_call`), which the owned pass already frees on every path. Moving D into
the None arm is unobservable: it reads only literals and allocates. Fixture
`owned-unwrap-or-fresh-default` (leak-checked).

## Status (2026-12-12): any default

The rewrite now takes a default of any shape. A default that is not
pure-fresh is bound ahead of the `match`, after the Option, so it is still
evaluated eagerly and in order: `(let [__ov_uwd_N D] (match o ...))` for `o`
a name, `(let [__ov_uwo_N A __ov_uwd_N D] (match __ov_uwo_N ...))`
otherwise. The default is then a local the arms hand on or drop. A `let`
whose body ends in such a call is rewritten before the nested-let merge
(`elab_let`, `src/compiler/elab_forms.c`), so `(let [o (maybe n)] (unwrap-or
o (dflt)))` is the one `let` `[o .. __ov_uwd_N ..]`; and a binder of a
take-hand-off Option local counts as a fresh leaf of a `let`'s value
(`ov_let_leaves_yield_fresh`). Fixture `owned-unwrap-or-any-default`
(leak-checked; interpreter, JIT and compiled print the same lines).

Still leaking:

- the Option a local of an outer `let` and the call not that `let`'s tail:
  `(let [o (maybe n)] (vec-len (unwrap-or o (dflt))))` leaks the default
  when `o` is `Some`, and `(let [o (maybe n) v (unwrap-or o (vec-of k))]
  (vec-len v))` leaks both. The hand-written `(let [d (dflt)] (match o (Some
  v) v (None) d))` in those positions leaks the same way, so this is the
  owned pass's, not the rewrite's: a nested `let` choosing between an outer
  local's payload and its own local;
- `o` a parameter: since 2026-12-12 the function's value is its payload or
  a fresh container (`owned_vec_returns_fresh_or_param`: the binder of a
  parameter's `match` is a fresh leaf of a `let`'s value while that fact is
  computed, as it already was of a bare `match`), so a caller passing a fresh
  Option, `(f (maybe n))`, frees the value; and one passing an Option local
  or parameter, `(let [r (f o)] ..)` or `(vec-len (f o))`, frees it where
  its word differs from `o`'s (`ov_ralias_local` under
  `g_ov_ralias_payload`: a niche Option's word is its payload or 0, so the
  same compare as for a container argument). A caller that hands the value
  on as its own, `(let [o (maybe n) r (f o)] r)` or `(let [o (maybe n)] (f
  o))`, is fresh too (`ov_let_yields_fresh`). Still leaking: `(f (Some v))`
  over a local, and `(Some r)` of such a value;
- `o` read again after the call (its payload handed on), `o` unwrapped twice,
  or `o` a `^mut` local.

## Status (2026-12-16): the let and `(Some v)` items closed

These are freed now, under the flag:

- The first item above: `(let [o (maybe n)] (vec-len (unwrap-or o
  (dflt))))` and `(let [o (maybe n) v (unwrap-or o (vec-of k))] (vec-len
  v))`. The fix landed with
  [owned-match-handoff-let-bound-leaks](../archive/owned-match-handoff-let-bound-leaks.md).
- `(f (Some v))` over a local `v` of the caller's `let`: `(let [v (vec-of
  n)] (vec-len (f (Some v))))`, `r (f (Some v))`, through `some`, under an
  arithmetic operator, and with `v` read again after the call. The let
  pre-rewrite binds such an argument first, `__ov_so_N (Some v)`
  (`elab_ov_lift_some`, `src/compiler/elab_forms.c`). That is an optional
  container local over an earlier local of its own `let`
  (`ov_optc_fresh_over_locals`), and a call over it was already freed.
- A function valued `(let [v (unwrap-or o D)] v)`: a one-binding `let`
  valued its binding is that init.

Fixture `owned-unwrap-or-some-of-local` (leak-checked).

Still leaking:

- `(Some r)` of a value that may be `o`'s own payload, `(let [o (maybe n) r
  (f o) p (Some r)] ..)`. `r` is dropped only where its word differs from
  `o`'s payload, so an owner over it would double-free on the other path.
- `o` read again after the call, `o` unwrapped twice, or `o` a `^mut`
  local. (Mostly closed: see the later 2026-12-16 status.)

Also freed since 2026-12-16: a function that binds the unwrapped value and
changes it before handing it back, `(let [v (unwrap-or o D)] (vec-push! v k)
v)` or the same with a hand `match`. Before, the default leaked inside it on
the `Some` path and every caller leaked the value. The fix has four parts:

- The default is dropped on the arm that takes the payload. This is the
  conditional hand-off over a later binding's init, `ov_cond_later_init`.
- The value is read as fresh through that binding
  (`ov_let_cond_init_fresh`).
- The parameter's return mask follows a `match` on the parameter whose arm
  hands on its binder (`g_ov_rpay_walk`, only in that inference walk).
- `unwrap-or` over a parameter, bound by a vector name, is spliced into the
  vector.

Fixture `owned-unwrap-or-callee-changes-value`.

## Status (2026-12-16, later): `o` read again, unwrapped twice, `^mut`

Freed now, under the flag:

- `o` read again after the call, `(let [o (maybe n) v (unwrap-or o (vec-of
  7))] (+ (vec-len v) (if (some? o) 1 0)))`, and `o` unwrapped twice. No
  take hand-off applies there, so the scope drop of an optional container
  or carrier sum local now walks again, this time reading the `match` as a
  view of `o` (`g_ov_rpay_walk`, which only the return-mask inference used
  before). If that walk passes, `o` is dropped at scope exit. The value
  bound to the `match` was already freed only where its fresh arm ran
  (`ov_mixed_leaves`' flag), so the two drops never free the same Vec.
- The same `match` or `if`, handed straight to a reader, `(vec-len
  (unwrap-or o (vec-of 7)))` with `o` read again or `^mut`, and `(vec-len
  (if c v (vec-of 7)))` over a local `v`. The fresh-argument hoist binds such
  an argument (`mixg`, `elab_owned_hoist_fresh_args`) and frees it after the
  call where a fresh leaf ran, as a `let` local of it is freed.
- A `^mut` local unwrapped in an inner `let`, `(set! o ..) (let [v
  (unwrap-or o (vec-of 7))] (vec-len v))`. `ov_mut_optc_local` runs the
  same retry with the view reading.

Fixture `owned-unwrap-or-option-read-again` (leak-checked; the interpreter
prints the same lines; 7224 B in 258 allocations before).

Still leaking (declined, never freed early): a `^mut` local `set!` while a
value unwrapped from it is still in use, `(let [v (unwrap-or o (vec-of 7))]
(set! o (maybe 9)) (vec-len v))`. Freeing what the `set!` replaces would
free `v`'s Vec. Also still leaking: a `let` whose value is the bound value,
`(let [o (maybe n) v (match o ..)] (if (some? o) v v))`.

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
