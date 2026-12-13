# cps-let-bound-sum-payload-box-leaks

Severity: low (a leak of one box per evaluation, 16 B in the repros; the
values are right). Flag-independent. Filed 2026-12-13, found while fixing
[await-of-boxed-sum-payload-inner-box-leaks](../archive/await-of-boxed-sum-payload-inner-box-leaks.md).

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
