# ctl-hoisted-sum-box-into-struct-field-leaks

> Status: resolved 2026-12-06 -- the tail-position `let` arm hands the box's
> owned mark on to the hoist binder, as emit_let_value always did. Fixture
> `ctl-hoisted-sum-box-into-struct-field` (leak-checked).

Severity: low (a 16-byte leak per construction, never an early free;
flag-independent). In a file that declares an effect, a struct constructor
whose by-value `Result` field is given a fresh `(ok ...)` / `(err ...)`
leaks the sum's box: the 16-byte cell the stdlib constructor function
returns. The same program without the `defeffect` line is clean.

## Repro

```turmeric
(defeffect ZzSweepAsk [] : int)
(defstruct G [r : (Result int cstr) n : int])
(defn mkg [k : int] : G (G (ok k) 7))
(defn use [] : int
  (let [g (mkg 2)]
    (match (.r g) (Ok v) (+ v (.n g)) (Err e) -1)))
(defn main [] : int
  (println (use))
  0)
```

`tur run` with leak detection on prints `9` and then reports 16 bytes lost
in one allocation. Drop the `defeffect` line and nothing leaks. Under
`--enable=owned-containers` the same leak shows on a `(Result (Vec int)
cstr)` field (the Vec itself is freed): `owned-struct-result-field`'s shapes
are clean only outside an effect unit.

## Root cause

(The analysis below was written before the fix and is half right: the `ok`
call's temp IS marked owned, and emit_let_value does hand the mark on to the
binder. The `let` here is a function's tail, which `emit_tail`'s
`tco_let_simple` arm emits inline through `emit_let_binding_decl` alone --
and that arm never handed the mark on. The fix shares the hand-off,
`emit_let_hoist_mark_take` / `emit_let_hoist_mark_give` in `emit_expr.c`,
with that arm in `emit_fns.c`.)

A unit that declares an effect binds a constructor's call arguments ahead
of it (`elab_hoist_control_operands`, `src/compiler/elab_call.c:789`), so
`(G (ok k) 7)` becomes `(let [__ctlhoist_N (ok k)] (G __ctlhoist_N 7))`.
Without the hoist, the `ok` call's temp is the argument the readback bridge
copies into the by-value field, and the bridge frees the box after the copy
(`src/compiler/emit_core.c`, the "Result half" of
inline-c-option-carrier-box-leaks, keyed on `emit_owned_carrier_is`). With
it, the call's temp is a `let` init: `emit_expr.c`'s let emission hands an
owned-carrier mark on from the init's temp to the `__ctlhoist_N` binder
(the `(Game (err "no"))` fix), but the `ok` call's temp is never marked --
`emit_call_result_is_owned_carrier` (`emit_expr.c:10799`) declines a call
stamped `sum_box_drop_after` (the pending-drain route), and that route's
drain belongs to the consuming call the hoist moved the box away from. So
the constructor reads `*(Result *)__ctlhoist_N` and nothing frees the box.

## Fix directions (as filed)

1. When the hoist moves a stamped call into a binding, clear the stamp (or
   mark the call's temp owned in the let emission), so the binder takes the
   owned-carrier mark and the constructor's readback frees the box.
2. Or drain the pending list at the hoisted constructor as the direct
   argument would have.

Found verifying the one-arm whole-struct hand-off (owned-containers-plan P5,
2026-12-06) in an effect unit.
