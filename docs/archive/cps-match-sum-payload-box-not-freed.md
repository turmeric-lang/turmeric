# A `match` lowered by the CPS backend never frees the scrutinee's struct payload box

**Status: RESOLVED 2026-11-29** -- see [Resolution](#resolution).

**Narrowed 2026-11-28: the repro below is fixed.** The CPS backend lowers
this `match` as a direct dispatch: it binds the scrutinee to a fresh binder
and hands the match to the direct emitter. That emitter's rule ("a fresh
producer's payload box is freed once the arm has copied its binders out",
`match_scrut_owns_vsp_box`, and the carrier-cell twin
`match_scrut_owns_carrier_cell`) then saw a variable, not the call.

`CT_MATCH.fresh_scrut` keeps the original call, and `emit_direct_match` passes
it through `MatchTailCtx`. It does so only when that call was delegated to
the direct emitter (`safe_to_delegate`), so it runs once per match and its box
is fresh each time; the rule then asks the call, as on the direct path.
Pinned by `tests/fixtures/cps-match-fresh-payload-freed` (leak-checked, both
engines; 48 B leaked before). turmeric-spices: `html/tests/sax_tokens.tur` and
`stats-formula/tests/formula_expand_test.tur` gain the free, and their tests
under `TUR_SANITIZE_PROGRAMS=1` show no memory-safety error (`html` 416 B
less leaked).

**A producer the CPS backend lowers, same day.** Under a multi-shot resume
such a producer can deliver one box to the match twice. Its box is now
registered with the entry's reap list once, through the new preamble helper
`__dk_reap_ptr_once` (kind 0, deduplicating, like `__dk_reap_closure_once`;
`MatchTailCtx.fresh_scrut_reap`), and freed after every resume. The split
runtime and 162 snapshots were regenerated for the helper, 7 lines each. A
carrier cell is left alone on that path, because a cell can be region memory
and kind 0 releases with `free`.

**The last shape, 2026-11-29:** `early` in
`tests/fixtures/cps-match-payload-multishot` builds its box, performs, then
returns it, so a multi-shot resume hands the same box out twice. It was not
stamped fresh at all (a `perform` in the body is an escape to the sum
freshness walk), so no consumer freed it: 16 B (known-leak). Fixed; see
[Resolution](#resolution).

**Severity: low-medium (leak, one box per match).** A by-value struct inside a
`(Result T E)` or `(Option T)` rides a heap box. A `match` on a fresh producer
owns that box and frees it once the arm has read its binders, on the direct
path. The same `match` in a function the CPS backend lowers, with an arm that
performs, does not.

Found 2026-11-24 while executing
[cps-byvalue-struct-with-closure-field](../archive/cps-byvalue-struct-with-closure-field.md).
Reproduces on `main` at `1227412b`; it has nothing to do with closure fields.

## Repro

```turmeric
(defeffect Log [x : int] : nil)
(defstruct ^copy P [raw : int handler : int])
(defn parser-new [n : int h : int] : (Result P int)
  (if (< n 0) (Err n) (Ok (P n h))))
(defn main [] : int
  (handle
    (match (parser-new 100 7)
      (Ok p)  (do (perform (Log (.raw p))) (println (+ (.raw p) (.handler p))))
      (Err e) (println e))
    (Log [x] k) (do (println x) (resume k nil)))
  0)
```

Built as `tests/run-leak-check.sh` builds:

```
SUMMARY: AddressSanitizer: 16 byte(s) leaked in 1 allocation(s).
```

Remove the `handle` and the `perform` and the same `match` leaks nothing.

## Root cause

The direct emitter frees the box in the arm, after the binder copies out
(`match_scrut_owns_vsp_box`, `src/compiler/emit_expr.c:7361`, from
[sum-payload-box-leaks-at-match](../archive/sum-payload-box-leaks-at-match.md)
fix 1):

```c
tur_adt_P p_8 = *(tur_adt_P *)(intptr_t)(__scrut->as.Ok._0);
...
if (__scrut->as.Ok._0) free((void *)(intptr_t)__scrut->as.Ok._0);
```

The CPS emitter's `emit_match` (`src/compiler/emit_cps_ir.c:11264`) emits the
binder copy and no free. A match with a control op in an arm cannot be
delegated whole to the direct emitter, so it never reaches the code above.

## Why it matters

The SAX parser constructors in turmeric-spices return
`(Result SaxParser ParseError)`. Measured on a probe of that shape (a
constructor returning `(Result P int)`, matched inside a `handle` body), the
leak is 16 B per parser, before and after the struct moved to the by-value
layout on 2026-11-27: it was the struct's carrier box, and is the Result's
payload box now. A capturing handler's env hangs off it (24 B more in the
probe).

## Fix directions

1. In `emit_match`, apply the direct emitter's rule: when the scrutinee is a
   fresh temp the match alone reads, register the arm's box with the boundary
   reap after the binders are read (`__dk_reap_ptr`). A reap and not a `free`:
   the arm's continuation can run again under a multi-shot resume and read the
   box a second time.
2. Check `match_field_is_ros_pointer_box` for the binder-copy precondition the
   direct rule depends on, and refuse an `is_var` arm the same way.

## Resolution

Fix direction 1, for the one consumer that can take a repeated box: the CPS
reap-once path, which already registered a CPS-lowered producer's box with
the outermost entry's reap list through `__dk_reap_ptr_once`. That list runs
when the outermost entry exits, after every resume it sees, and the helper
skips a box it already holds -- so a box delivered twice is freed once, after
both deliveries.

- **A second freshness stamp** (`Binding.returns_fresh_sum_box_reaped`,
  `src/compiler/expr.h`): fresh up to a perform. `elab_stamp_sum_freshness`
  (`src/compiler/elab_fns.c`) decides it, when the strict walk says no, by the
  same walk with `g_fresh_reaped` set: the returned `let` binding's escape
  checks go through `sum_box_binding_escapes_reaped`
  (`src/compiler/emit_core.c`), where a `perform` is not an escape but its
  arguments still are, and a static call of a callee so stamped forwards it
  (`wrap` below). A greatest fixed point like the strict stamp; no
  parameter-forwarding mask.
- **One reader.** `match_scrut_owns_vsp_box` (`src/compiler/emit_expr.c`)
  accepts `call_returns_fresh_sum_box_reaped` only when the match is on the
  reap-once path (`MatchTailCtx.fresh_scrut` with `fresh_scrut_reap`).
  Nothing that frees in place reads the new stamp, so a direct-path consumer
  still sees `early` as not fresh.

`cps-match-payload-multishot` lost its `known-leak` marker and gained
`early2` (the same shape behind a `Pick` the handler resumes twice -- one box,
two deliveries) and `wrap`, which forwards it. Leak-clean, no double free.

What the stamp still declines is the strict walk's own limit: a `let` binding
returned from inside an `if` or `match` arm is not followed (only `do` and
ascriptions are peeled), on either stamp. That is not specific to the CPS
path.

