# let-bound-sum-payload-captured-by-lambda-leaks

Severity: low (a leak of one box per evaluation, 16 B in the repros; the
values are right, never an early free). Flag-independent. Filed and narrowed
2026-12-13, found probing shapes around
[cps-let-bound-sum-payload-box-leaks](../archive/cps-let-bound-sum-payload-box-leaks.md).

A `let` local holding a fresh sum whose payload is a record wider than a word,
such as `(Option Pt)`, keeps the payload in a malloc'd box. The scope frees it
at exit (`let_binding_vsp_box_freeable`, `src/compiler/emit_expr.c`) unless
the escape walk sees the local leave. That walk read any capture by a lambda
as an escape. The lambda's env copies the sum's header and its drop glue
frees none of it, so a captured local's box had no owner at all:

```turmeric
(defstruct Pt [x : int y : int])
(defn mko [k : int] : (Option Pt) (if (> k 0) (Some (Pt k (* k 10))) (None)))

(defn cap-read [k : int] : int
  (let [o (mko k)
        f (fn [] : int (match o (Some p) (.x p) (None) -1))]   ; 16 B leaked
    (+ (f) (match o (Some p) (.y p) (None) 0))))
```

## Fixed 2026-12-13

`vsp_let_init_escapes` (`src/compiler/emit_expr.c`) asks the question the
recursive spine already asks of such a lambda
(`localowned_capturing_closure_confined`, `src/compiler/emit_core.c`). A
lambda that the same `let` binds, later than the local, is no escape when two
things hold:

- its body keeps nothing of the box (a pointer result is refused);
- every later use of the lambda is a call, including a hand-off to a callee
  that only calls it.

Both the direct scope-exit free and its CPS twin
(`emit_let_binding_vsp_box_reapable`) use it. On the CPS path a `perform` in
the lambda's scope is no escape either, because the reap list waits for every
resume. A `^multishot` resume therefore calls the lambda twice over a live
box. A lambda stored in a global keeps the box, which is not freed.

The interpreter could not run the multi-shot half of the fixture. A lambda
whose body is a `match` read as "may perform" (`ws_has_perform`,
`src/turi/eval.c`, had no `EX_MATCH` arm), so the handle fell back to the
one-shot fiber and failed at the second resume. A match now answers from its
parts.

Fixture `sum-payload-captured-by-local-lambda-freed` (leak-checked; compiled,
`turi` and the JIT print the same).

## Still leaking

1. A lambda whose result is the box, `(fn [] : (Option Pt) o)`, called in the
   scope and matched there. Its result is an alias of the box, and the walk
   refuses a pointer result outright rather than following where the call's
   value goes.
2. A lambda captured by another lambda, even when that one is only called:
   `(let [o .. f (fn [] .. o ..) g (fn [] (+ 1 (f)))] (g))`. A capture of `f`
   is not a call, so `f` reads as leaving.
3. A lambda that is not bound by the `let`, such as one written inline as an
   argument, `(vec-map v (fn [x] .. o ..))`. The rule only looks at the `let`'s
   own later inits.

## Fix directions

- (1) Track the call's result as an alias, as `resalias_param_mask` does for a
  callee that hands its argument back. The box is then confined when every
  such call's value is.
- (2) Follow a capture of the lambda by a lambda the same `let` binds, with
  the same rule, recursively.
- (3) An inline lambda passed to a callee that keeps its argument nowhere
  (`nonretain_ptr_param_mask`) could be read as a call there.
