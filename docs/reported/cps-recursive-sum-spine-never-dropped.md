# A recursive by-value sum's spine is not always dropped on the CPS path

**Severity: low (leak, 24 B per node).** Never a use-after-free: nothing on
the CPS path frees a node another copy still reads. Flag-independent,
compiled path. Filed 2026-12-05 while fixing
[cps-recursive-sum-walk-in-performing-fn-refused](../archive/cps-recursive-sum-walk-in-performing-fn-refused.md).

## Fixed: `let` locals (2026-12-06)

A `let` local of such a sum is dropped when the function holding it is on
the CPS path, for all of these shapes:

- a local of a function that installs a `handle`;
- a local of a performing function, read after the perform, including a
  match binder of it (`rest` of `(SCons h rest)`) read after the perform;
- a local bound inside a loop of performs;
- a local bound after a `^multishot` perform, once per resume;
- a `handle`'s value bound by a `let`, `(let [s (handle (build 3) ..)] ..)`;
- a local of a function whose continuation is stored past its `handle` and
  resumed later.

The entry boundary's reap list frees the spine (reap kind 5: a copy of the
by-value header in its own block, dropped once every resume the entry sees
has run). The elaborator flags the local `drops_local_owned_reaped` when the
direct path's confinement walk passes with a `perform` not counted as an
escape. A `perform`'s own arguments are still escapes, and E0500 refuses a
move-only sum held across a `^multishot` perform, so the same spine is never
pushed twice. A continuation stored and resumed later pushes the reap only
when the scope's tail runs. Fixture: `cps-recursive-sum-spine-dropped`
(leak-checked).

## Still open

Each of these prints the right answer and leaks the sum's nodes:

```turmeric
(defeffect Tick [] : int)
(defdata St (SNil) (SCons :int :St))
(defn total [xs : St] : int
  (match xs (SCons v rest) (+ v (total rest)) _ 0))
(defn head0 [xs : St] : int
  (let [_t (perform (Tick))] (match xs (SCons v rest) v _ 0)))
(defn main [] : int
  (println (handle (head0 (SCons 1 (SCons 2 (SNil)))) (Tick [] k) (resume k 0)))
  0)
```

- **A fresh argument to a performing callee** (above, 48 B). A fresh
  `handle` value handed straight to a reader, `(total (handle (build 3) ..))`,
  is the same shape. So is a fresh closure-sum chain,
  `(run-ch (Link (fn ..) (Link (fn ..) (End))))`.
- **A fresh argument whose callee's perform is answered `^multishot`.** The
  continuation after the call runs once per resume, so a drop placed there
  would run twice.
- **A local lent to a performing callee**,
  `(let [s (SCons ..)] (handle (sum-ticks s) ..))`. The callee's continuation
  may be stored in a global and resumed after the caller's scope has ended
  (effect-stored-k-in-global). So the caller cannot drop `s` at its scope
  exit, nor at the entry boundary, on the strength of the callee's parameter
  mask alone.
- **A value a handler hands to `resume`**, `(handle (f) (GetSt [] k) (resume k
  (build 4)))`: the performing side's `let` local is bound to the perform's
  result, which nothing marks owned.

## Root cause of what remains

`byval_fnfield_only_product` (`src/compiler/emit_cps_ir.c`) admits a
recursive sum's own spine as a borrowed bundle of words: every parameter,
continuation-env copy and slot box borrows the head. The owner is the `let`
that binds it, which is now reaped, or the caller that passes it fresh. No
CPS call site drops a fresh argument after the callee returns.

## Fix directions

- Drop a fresh recursive-sum argument after a CPS call returns, in the
  continuation the call lands in, when the callee does not hand its parameter
  back. This needs a guard against a `^multishot` resume re-running that
  continuation: per-entry reap with a header copy, as the `let` reap does, is
  one option.
- Mark a perform's result owned when every handler of the effect resumes with
  a fresh value. That is not knowable per perform site in general.
