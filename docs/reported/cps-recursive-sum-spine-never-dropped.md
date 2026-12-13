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

## Fixed: fresh arguments (2026-12-06)

A fresh value handed straight to a callee that keeps it nowhere is freed on
the CPS path too:

- `(head0 (SCons 1 (SCons 2 (SNil))))`, `(sum-ticks (build 3))`,
  `(two (build 2) 5)`, `(+ t (head0 (build t)))` -- a performing callee,
  tail or not. The call site registers the spine with the entry boundary's
  reap list (`emit_tailcall_lent_spine_reaps`, `src/compiler/emit_cps_ir.c`).
  The callee's parameter counts as lent when the perform-tolerant walk finds
  it kept nowhere (`own_cps_lend_mask`, `src/compiler/emit_core.c`, a greatest
  fixed point over the program).
- The same call answered `^multishot`: the reap runs once, after every
  resume.
- A fresh closure-sum chain, `(run-ch (Link (fn ..) (Link (fn ..) (End))))`.
- A `handle` value handed to a direct reader, `(total (handle (btick 3) ..))`.
  A `cps->direct` call frees it right after the call returns.

Every argument after the value must be trivially pure, and the value itself
must be split-free (`emit_own_expr_split_free`): no perform may run between
the build of any part of it and the call. So each run of the call site has
its own spine.

The split those guards leave out, `(ins (build 2) (perform (Tick)))` answered
`^multishot`, used to re-run `ins` over the same spine once per resume. `ins`
takes its parameter apart, so that was a use-after-free on every build. It is
now TUR-E0500, as the let-bound spelling already was
([multishot-perform-after-unique-temp-uaf](../archive/multishot-perform-after-unique-temp-uaf.md)).

Fixture: `cps-recursive-sum-spine-dropped` (leak-checked).

## Fixed: a local lent to a performing callee (2026-12-13)

`(let [s (build 3)] (handle (sum-ticks s) ..))`, and the same `let` in a
performing caller, `(let [s (build n)] (+ n (sum-ticks s)))`, now reap the
spine at the entry boundary, as a fresh argument is reaped.

The elaborator read the hand-off as a real move: `sum-ticks` performs, so its
direct lend mask (`nonretain_ptr_param_mask`) leaves the parameter out. Such a
local is now flagged `spine_reap_cps_lend` (`src/compiler/elab_forms.c`): a
candidate for the CPS reap alone, never for a direct drop. The CPS backend
then asks the strict confinement walk again (`emit_let_spine_reapable_cps_lend`,
`src/compiler/emit_core.c`) with two changes:

- a `perform` is no escape;
- a static callee's `own_cps_lend_mask` bit counts as a lend.

That mask is final only at emit time. The walk still treats every other
hand-off as an escape. In that mode it also reads into a `handle`, whose value
is its body's or a clause's; the direct answers are unchanged.

The reap waits for every resume, so a `^multishot` resume reads a live spine.
A continuation a handler stores in a global and resumes after the entry has
exited finds it too, because the reap list is parked meanwhile. A callee that
takes its parameter apart does not discharge it on this path, so nothing is
freed twice. That was checked with a match before the perform, a match after
it, and a call handing back the tail.

Fixture: `cps-recursive-sum-spine-lent-local-reaped` (leak-checked; compiled,
`turi` and the JIT print the same).

## Still open

Each of these prints the right answer and leaks the sum's nodes:

- **A value a handler hands to `resume`**, `(handle (f) (GetSt [] k) (resume k
  (build 4)))`: the performing side's `let` local is bound to the perform's
  result, which nothing marks owned.
- **A `handle` value whose clause does more than resume**, e.g.
  `(Tick [] ^multishot k) (do (resume k 1) (resume k 2))`: the split-free walk
  answers no for a `do`.

## Root cause of what remains

`byval_fnfield_only_product` (`src/compiler/emit_cps_ir.c`) admits a
recursive sum's own spine as a borrowed bundle of words: every parameter,
continuation-env copy and slot box borrows the head. The owner is the `let`
that binds it, which is now reaped, or the caller that passes it fresh or
lends it, which now reaps it too. A perform's result has no owner the
analysis can name.

## Fix directions

- Mark a perform's result owned when every handler of the effect resumes with
  a fresh value. That is not knowable per perform site in general.
