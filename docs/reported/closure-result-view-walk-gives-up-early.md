# The "may the result view a capture" walk gives up on common call forms, keeping the env and never releasing its capture

**Severity: low-medium (a leak per spawn or call, and a Drop instance that
never runs).** Filed 2026-11-30: the second of the two lifts for
[async-capturing-body-env-never-freed](async-capturing-body-env-never-freed.md)'s
"a result that may view a capture" -- the part that is caution, not
necessity. Not started, beyond one type test (below).

## What happens

A closure whose env glue releases a capture -- a Drop-instance value, an
owned `^fat` closure -- may only be dropped by whoever owns it when the
body's RESULT cannot still refer to that capture. A scalar result cannot.
For any other result `closure_env_drop_ok_under_scalar_result`
(`src/compiler/emit_core.c`) asks a syntactic walk over the body's result
positions, `closure_result_may_view_capture`, and the walk answers "may view"
whenever it meets something it does not model. The env is then kept: the box
leaks, and the capture's `drop` never runs.

Four forms it gives up on, each with a result that plainly holds nothing of
`w` (`Res` is an `^affine` opaque with a Drop instance):

```turmeric
;; a. a call through a function value
(fn [] : cstr (g (peek w)))
;; b. a class method (dictionary dispatch)
(fn [] : cstr (tag-of (peek w)))
;; c. a field read
(fn [] : cstr (.name (Rec "r" (peek w))))
;; d. a callee whose body is inline C, handed the capture
(fn [] : cstr (label w))
```

Measured 2026-11-30 on the async paths, one spawn each -- a lambda written at
the spawn and awaited there (a, b, c) and a let-bound body spawned and driven
(b): the live `Res` count climbs by one per spawn, and LeakSanitizer reports
the box each time (120 B in 4 allocations for the four).

A plain CALL of the same let-bound lambdas frees them: the let's gate
(`let_binding_env_freeable`, `src/compiler/emit_expr.c`) also accepts a
result TYPE that can own nothing releasable (`type_is_plain_data`: numbers,
strings, and sums or records of those), added 2026-11-30 with
closure-returning-affine-capture-drops-it-twice so that gate would not
regress them. `tests/fixtures/closure-plain-result-env-freed` pins the four.
The async paths do not use the type test yet -- see direction 1 for why it
cannot simply be copied over.

## Root cause, form by form

In `closure_result_may_view_capture`:

- **`EX_CALL`, anything but a direct call to a named global** (a call through
  a local or parameter, a closure, a dictionary call): answers
  `expr_mentions_capture(x) || crv_mentions_local(x)` -- "may view" if a
  capture is named ANYWHERE in the call, even inside an argument that is a
  plain number (`(peek w)`).
- **`default:`** answers "may view" for every expression kind without an arm.
  `EX_FIELD` is the common one; `EX_AWAIT`, `EX_ASYNC`, `EX_WHILE`, `EX_SET`
  and the rest of the statement-like forms are there too.
- **A direct call whose callee has an inline-C body** and is handed something
  that may view a capture: `callee_param_result_may_view` cannot see into C,
  so the parameter counts as returned.

## Fix directions

1. **Ask the type first, where that is sound.** A result made only of
   NUMBERS (and sums or records of numbers) can neither be a capture nor
   point at one, whatever expression produced it: `(Option int)`, a record
   of ints and floats. That needs no walk at all and clears most of form (a).
   A `cstr` is different -- it cannot OWN a capture, but it can point into
   memory a capture's `drop` frees (say `(fn [] : cstr (buf->cstr sb))` over a
   Drop-instance buffer), and the future keeps it after the env is gone. So
   the let's `type_is_plain_data`, which admits a cstr because the let
   freed such closures before, is not the test for a spawn: the async gate
   wants a numbers-only variant, and a cstr result still goes to the walk.
2. **An indirect or dictionary call views a capture only through what it is
   handed.** Replace "names a capture anywhere" with the per-argument test
   the direct-call arm already uses (`crv_arg_may_view`): an argument that
   is a plain number, a literal or a parameter hands the callee nothing. The
   callee VALUE counts as one more argument (a captured closure called in
   result position may return something of its own env); a dictionary is
   static and hands over nothing. Forms (a) and (b) then clear.
3. **A field read views what its receiver views.** Recurse into the
   receiver; a field whose own type is a number is already cleared by
   `crv_is_plain_number` on the way in. Form (c) clears.
4. **Name the statement-like forms.** `while` and `set!` yield nil; an
   `await` yields what the awaited body's result may view; an `async` yields
   a future that views its spawned closure. Each is one arm in place of the
   blanket `default:`.
5. **An inline-C callee handed a capture stays as it is** (form d) until C
   can promise something -- an annotation on the callee saying its result
   keeps nothing of a parameter. Today `^borrow` on the parameter promises
   only that the callee does not CONSUME it. Designed in
   [inline-c-cannot-vouch-for-captures-or-params](inline-c-cannot-vouch-for-captures-or-params.md),
   part B.

Each of 2-4 turns a kept env into a freed one, so each wants its own
leak-checked fixture with the live count, on the three async paths that
consult the walk: the spawn that owns a lambda written there
(`async_spawn_owns_env`), the counted box (`closure_env_spawn_shareable`),
and the settled spawn (`esc_spawned_env_drop_ok`).

## Found measuring this

`(match (await (async (fn [] : (Option int) (wrap k)))) ...)` -- awaiting a
spawn whose body returns an `(Option int)` and matching the value --
segfaulted (fixed 2026-12-06). See
[await-of-spawn-returning-option-segfaults](../archive/await-of-spawn-returning-option-segfaults.md).
