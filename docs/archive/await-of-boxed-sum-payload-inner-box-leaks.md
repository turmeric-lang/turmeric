# Matching an awaited sum leaks a payload the sum keeps in a box

**RESOLVED 2026-12-13.** A `match` on `(await (async THUNK))` now owns the
awaited sum when the thunk mints it, and frees its boxed payload. See
"Resolution" at the end.

**Severity: low (a leak of one box per await, 16-40 B in the repros; the
values are right).** Filed 2026-12-05, found executing
[await-of-spawn-returning-option-segfaults](../archive/await-of-spawn-returning-option-segfaults.md).
These shapes did not compile on `main` before that fix (the await was typed
`int`), so the leak is new only in the sense that the program now runs.

## Repro

```turmeric
(defstruct Pt [x : int y : int])
(defn nested [k : int] : int
  (match (await (async (fn [] : (Option Pt) (if (> k 0) (Some (Pt k (* k 10))) (None)))))
    (Some p) (+ (.x p) (.y p))
    (None)   -1))
(defn main [] : nil
  (println (nested 3)))   ; 33, and LSan: 16 B leaked from the thunk
```

`(Result Big cstr)` with a five-field record leaks 40 B the same way
(`await-spawn-aggregate-payload-held`'s `wide-res`).

The same `match` on a call -- `(match (mko k) (Some p) ...)` with `mko`
returning that `(Option Pt)` -- frees the `Pt` box: no leak.

## Root cause

`(Option Pt)` is a by-value sum whose `Some` payload is a record wider than a
word, so the monomorph stores it as a pointer to a malloc'd `Pt`
(`adt_field_is_wide_box`).  The future carries the sum itself correctly -- a
box of the `tur_adt_Option__Pt` (async_payload.h) that the await copies out
and frees -- but the `Pt` box INSIDE it has no owner.

A `match` frees such a payload when its scrutinee is a fresh producer, and
"fresh producer" means a call (`emit_call_returns_fresh_sum_box`,
`emit_init_owns_fresh_sum`, `src/compiler/emit_expr.c` ~3830-3920; the
elaborator's `call_returns_fresh_sum_box`, `elab_fns.c:491`).  An `EX_AWAIT`
is never one, so the arm binds the payload and nothing frees it.

## Fix directions

- Count an await that owns its future (`(await (async f))`, the spawn's
  `EX_ASYNC` written at the await) as a fresh producer exactly when a call
  to the thunk would be one: the value it hands back is the thunk's result,
  moved through the future's box and no one else's.
- The freshness walk is being reworked for the owned-containers plan (the
  related `generic-sum-wide-struct-box-has-no-owner` is filed on that
  branch, not yet on `main`), so this is best done there or after it lands.

## Resolution (2026-12-13)

The first fix direction. `await_returns_fresh_sum_box` (`src/compiler/elab_fns.c`,
beside `call_returns_fresh_sum_box`) answers the freshness question for an
await. Only an await of a spawn written at it, `(await (async THUNK))`, is
fresh. The await owns that future (await-of-fresh-spawn-future-never-freed),
so the value it copies out is the thunk's result. It is fresh exactly when a
call of the thunk would be: a lambda whose body passes
`elab_body_returns_fresh_sum_box`, or a function flagged
`returns_fresh_sum_box`. A thunk that hands back a capture or a global is not
fresh, and neither is a future the program holds.

Nor is an await whose type is still open, `(Option A)` in a generic body. Its
lambda is emitted once, erased, so `(Some x)` stores the captured `x` word:
for `A := Pt` that is the box the closure env owns and frees, not a copy at
the monomorph's layout. Treating it as fresh double-freed the box in
`generic-spawn-of-tyvar-sum-lambda`, which the first cut of this fix tripped.

Two consumers ask it:

- `build_direct_match_term` (`src/passes/cps_ir.c`) records such an await as
  the CPS direct-dispatch match's `fresh_scrut`, as it records a call. An
  await is always CPS-lowered, so `fresh_scrut_reap` is set and the box goes
  on the entry's reap list once (`__dk_reap_ptr_once`). That also covers a
  parked await, whose continuation runs after a resume.
- `match_scrut_owns_vsp_box` (`src/compiler/emit_expr.c`) accepts the await
  as the scrutinee, so the direct emitter frees the box with a plain `free`
  where it keeps the await (a recursive await).

Fixture `await-boxed-sum-payload-freed` (leak-checked, the same output on all
three engines). It covers a lambda, a call inside the lambda, a named thunk,
the five-field `(Result Big cstr)`, two awaits in a row, a recursive await,
and a thunk returning a global's sum (kept). A parked await of an
`(Option Pt)` was checked by hand: the box is reaped, and no ASan error.

Not covered, and filed as
[cps-let-bound-sum-payload-box-leaks](cps-let-bound-sum-payload-box-leaks.md)
(since resolved):
the awaited sum bound by a `let` first, `(let [o (await (async ...))] (match
o ...))`. The same leak happens for a fresh call bound by a `let` after a
`perform`, so it is the CPS backend's gap, not the await's.
