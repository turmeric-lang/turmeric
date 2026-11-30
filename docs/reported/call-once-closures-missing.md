# There is no call-once closure, so a lambda cannot soundly move a capture out

**Severity: medium (an expressiveness hole with a soundness bug and two leaks
behind it).** Filed 2026-11-30 as the design the root of
[closure-returning-affine-capture-drops-it-twice](closure-returning-affine-capture-drops-it-twice.md)
needs, and the first of the two lifts for
[async-capturing-body-env-never-freed](async-capturing-body-env-never-freed.md)'s
"a result that may view a capture". Not started.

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

## A first step that needs no new type

Refuse the lambda unless it is consumed where it is written: the operand of
`async`, or the head of an immediate call. Everything else that moves a
capture out is an error at the lambda ("moves captured `w` out; this closure
could be called more than once"). That closes cost 1, turns cost 3 into the
spawn owning its box, and leaves cost 2 as an error instead of a leak. It
breaks any program that binds such a lambda to a local first, so it wants a
pass over the stdlib and turmeric-spices before it lands.
