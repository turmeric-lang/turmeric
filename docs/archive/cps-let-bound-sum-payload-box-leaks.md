# cps-let-bound-sum-payload-box-leaks

**RESOLVED 2026-12-13.** A `let` local of a fresh boxed-payload sum that the
CPS backend binds in a continuation now puts the box on the entry's reap list
once. See "Resolution" at the end.

Severity: low (a leak of one box per evaluation, 16 B in the repros; the
values are right). Flag-independent. Filed 2026-12-13, found while fixing
[await-of-boxed-sum-payload-inner-box-leaks](await-of-boxed-sum-payload-inner-box-leaks.md).

A `let` local holding a fresh sum whose payload is a record wider than a word,
such as `(Option Pt)`, is freed at scope end on the direct path. In a function
the CPS backend lowers, it is not freed when the binding lands in a
continuation: bound after a `perform`, or bound to an `await`.

## Repro

```turmeric
(defstruct Pt [x : int y : int])
(defeffect Ask [] : int)
(defn mko [k : int] : (Option Pt) (if (> k 0) (Some (Pt k (* k 10))) (None)))

(defn after-perform [k : int] : int
  (let [j (perform (Ask))
        o (mko (+ k j))]           ; 16 B leaked per call
    (match o (Some p) (+ (.x p) (.y p)) (None) -1)))

(defn let-awaited [k : int] : int
  (let [o (await (async (fn [] : (Option Pt) (mko k))))]   ; 16 B per call
    (match o (Some p) (.y p) (None) -1)))

(defn main [] : nil
  (println (handle (after-perform 3) (Ask [] r) (resume r 0)))   ; 33
  (println (let-awaited 6)))                                     ; 60
```

These shapes are freed:

- the same `let` in a function with no `perform`/`await` (the scope-end drop,
  `free(o.as.Some._0)`);
- the same `match` with the call or the await written as the scrutinee
  (`fresh_scrut`, `match_scrut_owns_vsp_box`), in a CPS function too.

## Root cause

On the direct path, a `let` whose init passes `emit_init_owns_fresh_sum`
(`src/compiler/emit_expr.c`) gets a scope-end drop of the boxed value-struct
payload. In the CPS backend the binding becomes a continuation's local: the
`o_10 = __ps_208` of a `CT_LETCALL`/letraw after the perform, or the
continuation's parameter after an await. Nothing registers a drop for it.
The CPS reaps that do exist cover a sum's closure fields
(`emit_letcall_sum_closure_reap`) and a recursive sum's spine (reap kind 5),
not a value-struct payload box.

## Fix directions

- Register the box on the entry's reap list at the binding, once
  (`__dk_reap_ptr_once`), when the init is a fresh producer
  (`emit_init_owns_fresh_sum`, or `await_returns_fresh_sum_box` for an await)
  and the local is confined to the continuation. That is the same test the
  direct path's scope drop applies, and the same reap-once release the
  CPS direct-dispatch match uses for its scrutinee.

## Resolution (2026-12-13)

The first fix direction. `emit_let_binding_vsp_box_reapable`
(`src/compiler/emit_expr.c`, beside `let_binding_vsp_box_freeable`) is the
direct path's scope-drop test, asked of a binding the CPS backend lowers:

- the local is immutable and not global;
- its C type is a sum whose payload rides in a box
  (`adt_app_has_boxed_struct_payload`);
- the init owns a fresh sum: `emit_init_owns_fresh_sum`, or
  `await_returns_fresh_sum_box` for an await;
- the local does not escape the body or a later init.

The escape test is `vsp_box_binding_escapes_reaped` (`src/compiler/emit_core.c`).
It is the direct walk with a `perform` let through (`g_esc_perform_ok`), since
the reap list outlives every continuation of the entry.

`emit_vsp_payload_reap` emits the release as `__dk_reap_ptr_once` over each
boxed payload, the reap-once form of `emit_boxed_struct_payload_free`. It is
called at three points, the ones that already reap a let-bound sum's closure
fields:

- a `CT_LETCALL` / let-raw binding (`emit_sum_let_closure_reap`): a `let` after
  a `perform`, and a `let` in a performing function's entry;
- a CPS tail call whose argument is the local (`emit_tailcall_sum_closure_reap`);
- an await. `CT_AWAIT` carries `sum_let` / `sum_let_idx` now, set by the same
  loop that marks a `CT_LETCALL`. `emit_await` hands them to `emit_lifted`
  (`g_lh_x_let`), which reaps the box after it loads the value parameter, in
  both the perform and the resume continuation.

The reap list frees a pointer once, so a `^multishot` resume that runs the
continuation twice still reads a live box both times. A local bound to a
global's sum, or to an await whose thunk hands the global back, is not fresh
and is kept.

Fixture `cps-let-bound-sum-payload-freed` (leak-checked; compiled, `turi` and
the JIT print the same). It covers a `let` after a perform, an awaited `let`,
a `let` before a perform read after it, the same with a two-shot resume, a
tail call taking the local, and two kept shapes: the global, and an await of
it.

