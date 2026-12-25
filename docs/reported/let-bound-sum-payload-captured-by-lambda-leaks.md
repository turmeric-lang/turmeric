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

## Fixed 2026-12-13: a lambda captured by another lambda

`(let [o .. f (fn [] .. o ..) g (fn [] (+ 1 (f)))] (g))` leaked the box,
because a capture of `f` is not a call, so `f` read as leaving. The rule now
follows it (`localowned_capturing_closure_confined_let`,
`src/compiler/emit_core.c`): a later lambda of the same `let` that captures
`f`, whose body only calls it, and which is itself confined the same way,
keeps nothing past the scope. That covers a chain of such lambdas (`h`
capturing `g` capturing `f`), a hand-off of `g` to a callee that only calls
it, and a `g` that calls a performing function, freed by the CPS reap after
every resume. A `g` stored in a global keeps the box. Fixture
`sum-payload-captured-by-lambda-chain-freed` (leak-checked, both flag arms).

## Fixed 2026-12-13: a lambda an inner `let` binds, or an argument

A lambda written as an argument, `(apply3 (fn [z] .. o ..))`, leaked the
box. The elaborator hoists such an argument into an inner `let`, and the
sum-box walk read any capture as an escape. That walk
(`vsp_box_binding_escapes`, `src/compiler/emit_core.c`) now takes one alias
of the closure walk: a lambda a `let` binds that captures the local is
another name for it. Its body is walked as the local's uses. Its own uses
must be calls, or hand-offs to a parameter that only calls it (the inferred
mask, `^borrow`, or the reaped box mask for the CPS reap). A lambda captured
by such a lambda is followed the same way. A lambda returned, stored or
handed to a keeping callee is an escape. Fixtures
`sum-payload-captured-by-lambda-arg-freed` (leak-checked, both flag arms)
and `sum-payload-captured-by-lambda-arg-kept`.

## Fixed 2026-12-13: a lambda argument to a callee that performs

`(let [o (mko k)] (apply-perf (fn [z] .. o ..)))` on the CPS path leaked
the lambda's env (24-32 B a call) and, despite what this report said
earlier, the box too (16 B a call). The CPS backend binds such an argument
in place, with no inner `let`. It packs it as a `tur_poly_fn_t` for a plain
`(fn [int] int)` parameter, or leaves a bare fat closure for a `^fat` one.
So neither owner applied:

- The entry boundary reaps a lambda argument only when its slot keeps
  nothing. `call_slot_nonretaining` (`src/passes/cps_ir.c`) asked only the
  strict mask, which is clear for any callee that performs. It now also
  takes the reaped mask (`nonretain_box_param_mask`), as a `let`-bound
  lambda handed to the same slot already was. The reap runs after every
  resume the entry sees, so a `perform` keeps nothing past it. The packed
  form was bound on the delegation path, which never marked it.
  `poly_wrap_letraw_mark_reap` marks it there, and `emit_letraw` reaps its
  `.env`.
- The box walk followed a capturing lambda only once a `let` named it. A
  lambda written straight into a slot that keeps nothing (the strict mask,
  `^borrow`, or the reaped mask under the reaped walk) now has its body
  walked as the local's uses (`binding_escapes_impl_x`'s call arm,
  `src/compiler/emit_core.c`).

A `^multishot` resume runs the lambda twice over the live env and box. A
callee that hands the lambda to one that stores it keeps both. The plain
`(fn [int] int)` form of a storing callee does not reach the CPS backend at
all: it is evicted on HEAD too. Fixtures
`cps-lambda-arg-to-performing-callee-freed` (leak-checked, both flag arms;
1512 B in 63 allocations before) and `cps-lambda-arg-to-performing-callee-kept`.

## Fixed 2026-12-13: a capturing lambda whose body performs

`(let [o .. f (fn [] .. o ..) g (fn [] (+ (perform (Ask)) (f)))] (g))` leaked
the box, 16 B a call, though the same `g` calling a performing function was
freed. The chain walk (`bc_lambda_confined_in_let`, `src/compiler/emit_core.c`)
refuses a capturing lambda whose body may hide inline C, and the conservative
check (`expr_subtree_has_inline_c`) reads a `perform` as possible inline C.
Under the reaped walk a `perform` is already no escape, so the walk now asks
the CPS form of that check (`expr_subtree_has_inline_c_cps`), as the
performing-callee masks do. `sum-payload-captured-by-lambda-chain-freed`
gained `c-perf-direct`, one-shot and `^multishot` (leak-checked, both flag
arms; 32 B in 2 allocations before, 0 now).

The one-lambda form, a lambda that captures `o` and performs, did not
compile on the CPS backend at all until 2026-12-25
([cps-performing-lambda-capturing-generic-sum-refused](../archive/cps-performing-lambda-capturing-generic-sum-refused.md)).
It compiles now and leaks the box: item 2 below.

## Still leaking

1. A lambda whose result is the box, `(fn [] : (Option Pt) o)`, called in the
   scope and matched there. Its result is an alias of the box, and the walk
   refuses a pointer result outright rather than following where the call's
   value goes.

2. The one-lambda form of the 2026-12-13 fix above, since it compiles
   (2026-12-25): `(let [o (Some (Pt k 2)) g (fn [] : int (+ (perform (Ask))
   (match o (Some p) (+ (.x p) (.y p)) (None) -1)))] (g))` leaks the 16 B
   box. LSan reports one fewer than the calls made (nothing for one call, 16
   B in one allocation for two, 32 B in two for three), so a single call
   reads as clean. `opt-pt` in
   `tests/fixtures/cps-performing-lambda-captures-generic-sum-kept` runs it
   twice.

## Fix directions

- (1) Track the call's result as an alias, as `resalias_param_mask` does for a
  callee that hands its argument back. The box is then confined when every
  such call's value is.
