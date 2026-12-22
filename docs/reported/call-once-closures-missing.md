# There is no call-once closure, so a lambda cannot soundly move a capture out

**Severity: medium (an expressiveness hole with a soundness bug and two leaks
behind it).** Filed 2026-11-30 as the design the root of
[closure-returning-affine-capture-drops-it-twice](../archive/closure-returning-affine-capture-drops-it-twice.md)
needs, and the first of the two lifts for
[async-capturing-body-env-never-freed](async-capturing-body-env-never-freed.md)'s
"a result that may view a capture".

**The first step landed 2026-12-06** (see "A first step that needs no new
type" below): cost 1, the double drop, is closed; costs 2 and 3, the box a
single call or a spawn leaves behind, are open.

## The hole

A lambda that captures an `^affine` / `^linear` value owns it: the capture is
moved into the env, and the env's drop glue releases it. A body may then move
it OUT again -- return it, hand it to a consuming parameter:

```turmeric
(let [w    (mk k)                ; `Res`, ^affine, with a Drop instance
      body (fn [] : Res w)]      ; moves `w` out through the result
  ...)
```

Such a lambda is only meaningful called once. Every fn type in the language
is callable any number of times, so nothing can say that.

## What it costs today

1. **A double drop.** `(let [a (body) b (body)] ...)` hands one `Res` to two
   owners and each drops it (the live count goes to -1). No diagnostic. This
   is closure-returning-affine-capture-drops-it-twice's open root.
2. **A box nobody can free.** Called once, the capture has left through the
   result, so the env must not run its glue -- and with no way to know the
   call was the last, the let keeps the box (24 B;
   `tests/fixtures/closure-returning-affine-capture-once`, known-leak).
3. **The async shape that "cannot be freed safely".** `(async (fn [] : Res
   w))` -- a spawn calls its body exactly once, which is precisely the
   consumer a call-once closure wants. Today the spawn may not own the box
   (its drop would release `w` under the future that holds it), so box and
   bookkeeping are kept for every such spawn.

## Sketch

Treat the closure itself as an affine value.

- **Classification.** A lambda is call-once when its body moves a capture
  out: a captured `^affine` / `^linear` binding in a consuming position (a
  result, an argument of a consuming parameter, a constructor field). A
  capture only borrowed (`(peek w)`, a `^borrow` parameter) does not count.
- **Type.** A `once` mark on the fn type, as `boxed` is one -- spelled
  `(fn-once [] Res)` or `^once` on the binding where it must be written. A
  call-once closure does not fit a plain `(fn ...)` parameter (which may call
  it twice); a parameter that calls its argument at most once says so. A
  plain closure fits a `once` parameter.
- **Use.** Calling a call-once closure CONSUMES the binding. A second call is
  the use-after-move the substructural checker already reports for a moved
  local (`UsageState`, `Binding.is_moved` and the branch-join bookkeeping:
  `return_.moved`, `owed_drops`).
- **Ownership at run time.** Two exits, both already expressible:
  - never called: the scope drops the closure as it does any affine local --
    the env's full glue, releasing the capture;
  - called: the call moves the captures out and frees the box alone. The
    call site knows statically which it is, as it does for any moved local.
- **Spawn.** `(async f)` consumes a call-once `f`; the spawn owns the box and
  frees it (box only) when the body settles. Item 3 above then needs no
  result analysis at all.

## Where it can go wrong

- **Higher-order parameters.** Most stdlib combinators take `(fn ...)` and
  may call it many times; a call-once lambda passed to `map` must be
  refused, with a message that says why. Which stdlib parameters are
  genuinely at-most-once (`option-map`, `with-region`'s thunk, `async`) needs
  an audit before any of them is marked.
- **Inference vs annotation.** Inferring `once` for a lambda literal is
  local. Through a `let` alias, an `if` join of two closures, a struct field
  or a generic `T`, the mark has to travel with the type or the value falls
  back to "refused".
- **Indirect calls.** The same trap as a consuming parameter
  (closure-stored-beyond-its-let-has-no-owner, fix direction 5): a value
  whose `once`-ness is not in its type is called by someone who cannot see
  it.
- **Two emitters.** The direct and the CPS call paths both have to free the
  box at the consuming call, and a multi-shot resume that re-runs a call of
  a call-once closure is a second call.

## A first step that needs no new type -- done 2026-12-06

Refuse the lambda unless it is consumed where it is written: the operand of
`async`, or the head of an immediate call. Everything else that moves a
capture out is an error at the lambda ("moves captured `w` out; this closure
could be called more than once"). That closes cost 1, turns cost 3 into the
spawn owning its box, and leaves cost 2 as an error instead of a leak. It
breaks any program that binds such a lambda to a local first, so it wants a
pass over the stdlib and turmeric-spices before it lands.

### What landed

Not quite the step sketched above: a `let` keeps a call-once lambda, since the
binding can carry the obligation, and a parameter can too.

- A lambda that consumes an `^affine` capture is typed unique (at most once),
  as one that consumes a `^unique` capture already was; one that consumes a
  `^linear` capture is linear. The `let` binding inherits it, so a second
  call, an alias plus two calls, and a call in a loop are refused.
- `^unique` (at most once) and `^linear` (exactly once) on a fn-typed
  parameter are the `once` mark: a call-once lambda fits one, and a second
  call inside the callee is refused. `with-region` and `session-spawn` take
  their thunk `^linear`.
- Anywhere else the value is refused: a plain parameter, a result, a field, a
  container. The allowed positions are a `let` init, a call head, the operand
  of `async` / `thread-spawn` / `catch-unwind`, and a `^unique` / `^linear`
  argument (`elab_once_fn_value_ok`, `src/compiler/elab_core.c`).

What is still open:

- **Cost 2, the box.** (Mostly fixed 2026-12-15, see the last section.)
  A bound call-once lambda that is called has moved its
  capture out through the result, so the let keeps the 24 B env box rather
  than run its glue; one never called (or called on one `if` arm only) keeps
  box and capture alike, a leak of the capture's resource. The elaborator now
  knows the binding is unique and whether it was moved on each path, which
  is what freeing the box alone after the call, and the full glue otherwise,
  needs. `closure-affine-capture-call-once` leaks 72 B for its three called
  shapes, so it is not leak-checked.
- **Cost 3, the spawn.** `(async (fn [] : Res w))` is accepted, as before;
  the spawn still does not own the box. (A let-bound lambda spawned once is
  owned by its spawn since 2026-12-15, see the last section.)
- **Positions.** The rule is positional: an `if` / `match` arm or a `do`
  tail that a `let` binds is refused although the binding would carry the
  obligation, and so is a stdlib higher-order function whose parameter is not
  marked. Only `with-region` and `session-spawn` were audited.

## A capture the body releases was released again by the env -- fixed 2026-12-15

The first step types a lambda by the capture's *qualifier*. A capture that
owns a Drop instance without being `^affine` at that point -- a `match`
binder of a sum payload, a parameter, a plain Drop opaque -- slipped past
it, and so did its consumption: the body released the value, the call
returned a scalar, and `closure_env_drop_ok_under_scalar_result` let the
let's env glue release it a second time (live -1, on the v0.73.0 compiler as
well):

```turmeric
(match o
  (Some r) (let [f (fn [] : int (do (rel r) 1))]
             (f))                 ; r released by the call, then by the glue
  (None)   0)
```

`Closure.consumes_capture` (`src/compiler/expr.h`) now records that the
body moved or used up a capture that owns a Drop value, directly or through
a sum payload or struct field (`elab_fns.c`, the widened `lin_snap`; a
`^heap` sum handed to a plain parameter is only lent, and a `^linear`
capture is never released by the glue). A consuming closure's env is never dropped under a scalar
result, and a let that names it -- by a call through the binding
(`call_.fn_binding`), a mention, or a capture -- keeps the box
(`let_names_binding`, `emit_expr.c`). Fixture
`closure-consuming-drop-capture-released-once` covers the applied, bound,
one-branch, binder and parameter shapes on all three engines.

Such a lambda is also typed unique now, as one using an `^affine` capture
is, so a second call `(+ (f) (f))` is TUR-E0201, and so is handing it to a
plain `(fn ...)` parameter (fixture
`errors/closure-releasing-binder-capture-called-twice`). Still open from
this shape: the kept box leaks (24 B) as in cost 2 -- fixed the same day,
below.

## Cost 2, the box: freed alone after a let's calls -- 2026-12-15

A let-bound lambda that spends a capture is now freed box-only at the
let's exit (`free` of the base allocation, no glue;
`let_binding_spent_env_freeable`, `src/compiler/emit_expr.c`) when every
mention of the binding is the head of a call through it and nothing the
call returns can point into the box: a scalar or plain result
(`closure_result_free_of_env`, `emit_core.c`) or an opaque word, which is a
copy of the slot -- `(fn [] : Res w)`. Lambdas applied where they are
written are hoisted into such a let, so they are covered too.
`closure-consuming-drop-capture-released-once` is leak-checked now, and
`closure-affine-capture-call-once` leaks only its `viaparam` shape (24 B,
was 72 B).

A path that never calls the lambda (fixed the same day): the lambda's
direct-style thunk clears its env's glue header on entry
(`closure_thunk_clears_header`, `emit_core.c`; the prologue in
`emit_fns.c`), and a NULL header is `tur_closure_drop`'s "free the base".
So the let's drop is a plain `TUR_CLOSURE_DROP`: after a call it frees the
box alone, and on a path without one it runs the full glue, which releases
the capture. Fixture `closure-consuming-capture-uncalled-path-released`
(leak-checked; compiled only -- the interpreter never frees a closure). A
colored body, which the CPS backend may lower, keeps the box-only free.

Cost 3 (the same day): a let-bound such lambda whose one use is an `async`
spawn is owned by the spawn now (`let_sole_use_is_spawn`), whose drop after
the run frees the box alone. `closure-returning-affine-capture-once` is
leak-clean and no longer a known leak.

Still open: a lambda handed to a `^unique` parameter -- the callee does not
own the box (`viaparam` in `closure-affine-capture-call-once`, 24 B) -- and
an `async` of a lambda written at the spawn rather than bound by a `let`.
