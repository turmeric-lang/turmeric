# A lambda that returns its own `^affine` capture hands one value out more than once

**Fixed 2026-12-06: the lambda is call-once, and every shape that could call
it twice is refused.** See "Fix" at the end. The 24 B box a single call
leaves behind is still open, in
[call-once-closures-missing](../reported/call-once-closures-missing.md).

**Narrowed 2026-11-30 (filed the same day): one call no longer drops the
capture twice.** See "What was fixed" below. The root -- the lambda may be
called twice -- is open.

**Severity: medium-high (a Drop instance runs twice on one value: a double
free for a real resource).**

Found 2026-11-30 while testing
[async-capturing-body-env-never-freed](../reported/async-capturing-body-env-never-freed.md)'s
fifteenth narrowing.

## Repro

```turmeric
(defopaque ^affine Res :int)
(defn mk [v : int] : Res (ctr 0) (:: v Res))         ; counts a construction
(defn rel [r : Res] : void (ctr 1) (:: r int) nil)   ; counts a release
(definstance Drop [Res] (drop [x] : void (rel x)))
(defn peek [^borrow r : Res] : int (:: r int))

(defn twice [k : int] : int
  (let [w    (mk k)
        body (fn [] : Res w)]
    (let [a (body)
          b (body)]
      (+ (peek a) (peek b)))))
```

(`ctr` and `live`, constructions minus releases, are the counter
`tests/fixtures/closure-returning-affine-capture-once` defines.)

`a` and `b` are the same `Res`; each is dropped at its scope exit, so `rel`
runs twice on it: `(twice 9)` prints 18 and `(live)` is then -1. No
diagnostic.

## Root cause

`w` is `^affine`. Capturing it moves it into the lambda's env (the env's drop
glue releases it). The body then moves it OUT again through its result, and
nothing stops the lambda being called a second time: the elaborator does not
treat "return a captured affine value" as consuming the closure. There is no
call-once closure type for it to require.

## What was fixed

Called ONCE, the same lambda dropped `w` twice by another route: the let
freed the env at scope exit with its full glue, releasing `w`, while the
call's result -- `w` itself -- was still live and dropped later by its
holder. `let_binding_env_freeable`'s result gate (`src/compiler/emit_expr.c`)
asked only whether the result could point into the BOX, by result kind, and
an opaque newtype over `int` reads as `TY_INT` there. It now also refuses an
env whose glue releases a capture when the result may view one
(`closure_env_drop_ok_under_scalar_result`, the gate the async spawn paths
already used). The env box is then kept: 24 B with no owner, since the
capture left through the result.

That gate's walk gives up on common call forms
([closure-result-view-walk-gives-up-early](../reported/closure-result-view-walk-gives-up-early.md)),
and as first pushed (`5938f2b6`) the let believed it: a lambda returning an
`(Option int)` or a cstr through a function value, a class method, an
inline-C callee or a field read kept its env and never released its capture,
where the let had freed it before. Fixed the same day: a result whose TYPE
can own nothing releasable (`type_is_plain_data`: numbers, strings, and sums
or records of those) is not the capture, so such a closure is freed as it
was. `tests/fixtures/closure-plain-result-env-freed` pins the four forms.

A result that WRAPS the capture, `(fn [] : (Option Res) (Some w))`, is kept
by the gate as it should be; that shape now shows
[matched-drop-payload-of-temporary-never-dropped](../reported/matched-drop-payload-of-temporary-never-dropped.md)
(the arm's binder never drops the payload), which the let's drop used to
hide.

On `main` at `a3102ddf` the single call still drops twice.

Pinned by `tests/fixtures/closure-returning-affine-capture-once`
(leak-checked as a known leak: the call and the spawned form, with the live
count).

Not checked against turmeric-spices: a closure with a Drop or owned `^fat`
capture whose result type is not plain data AND whose result the walk cannot
clear is kept now where it was freed before, which is a leak, never a memory
error.

## Fix directions

1. **Reject it.** A lambda whose body moves a captured `^affine` / `^linear`
   value out (returns it, or passes it to a consuming parameter) is callable
   once. Without a call-once fn type, the simplest sound rule is an error at
   the lambda: "moves captured `w` out; a closure may be called more than
   once". `^copy` captures and borrows are unaffected.
2. **A call-once closure**
   ([call-once-closures-missing](../reported/call-once-closures-missing.md)). Type such a lambda as consumed by its call, so
   `(body)` twice is the use-after-move the checker already reports for a
   moved local. Its env then owns nothing after the call and the box can be
   freed by the call itself, which also closes the 24 B above.

## Fix

Fix direction 1, extended so a bound lambda keeps working (2026-12-06).

- **Call-once.** closure-capture-escapes-linearity already made a lambda
  that consumes a captured `^linear` / `^unique` value linear / unique. The
  capture snapshot in `elab_fn` (`src/compiler/elab_fns.c`) now covers
  `^affine` bindings too: a body that USES an affine capture (returns it,
  hands it to a consuming parameter) spends its one use per call, so the
  lambda is typed `CK_UNIQUE`. A `^borrow` argument rolls the use back, so a
  lambda that only lends its capture is unaffected.
- **Called twice, or aliased and each called once:** TUR-E0201, through the
  unique checks that already existed.
- **Called in a loop's body:** TUR-E0201 (`elab_while`'s move check now covers
  a unique fn binding).
- **Anywhere it could be called twice:** a call-once closure may only be
  written as a `let` init, a call head, the operand of `async` /
  `thread-spawn` / `catch-unwind`, or the argument of a `^unique` / `^linear`
  parameter (`Elab.once_fn_ok_form`, checked by `elab_once_fn_value_ok` at
  the lambda and at every use of a bound one). A plain `(fn ...)` parameter,
  a result, a struct field, a container or a `set!` is refused: TUR-E0201,
  or TUR-E0102 for a linear closure. `(rc/of ..)` keeps its own TUR-E0103 /
  TUR-E0202.

The last item closes the same hole for linear closures, which a plain
`(fn ...)` parameter took without complaint (passed on, then called twice:
live count -1). `with-region` and `session-spawn` call their thunk once and
now say so (`^linear`); a lambda that consumes a session endpoint or a
promise is what they are usually handed.

Fixtures: `closure-affine-capture-call-once` (the accepted shapes, live count
0), `errors/closure-affine-capture-called-twice` (twice, plain parameter,
loop, result, struct field), `errors/closure-linear-capture-passed-to-plain-param`.
`region-escape-via-store`'s `link-v` borrows its node now: the closure it
pushed into a `(Vec (fn [] int))` consumed a unique `^heap` node per call.

The rule is positional, so a consuming lambda written as one arm of an `if`
whose value a `let` binds is refused even though the binding would carry the
obligation. The substructural-types guide lists where one may go.
