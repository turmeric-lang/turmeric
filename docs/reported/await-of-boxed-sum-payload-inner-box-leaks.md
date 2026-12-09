# Matching an awaited sum leaks a payload the sum keeps in a box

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
