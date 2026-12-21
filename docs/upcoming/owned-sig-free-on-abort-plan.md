# Plan: free what a continuation held when a handler does not resume it

> **Status:** Draft, 2026-12-21. Not started. Part of the
> [owned-signatures spike](owned-signatures-spike-plan.md) (R2: parity with
> owned-containers). Fixes the leak of
> [owned-sig-non-resuming-handler-leaks-silently](../reported/owned-sig-non-resuming-handler-leaks-silently.md),
> whose warning (TUR-W0730) was built first, 2026-12-21 (run 43), and stays
> for what this plan does not cover.

## The problem

A handler clause that does not resume its continuation is how this language
does exceptions and early exit (`Fail` and `Abort` in `stdlib/effects.tur`,
whose comment says the handler "must not resume k"). Under
`--enable=owned-sig`, an owner live across the `perform` is freed by a free
written after the perform, on the path the continuation runs. When the
handler drops the continuation, that free never runs: probe `n92` leaks its
two vectors (112 B), flag on or off.

Making such handlers an error was considered and rejected (2026-12-21): it
would forbid the stdlib's own `Fail` / `Abort` design and a common style,
to avoid a leak.

## What already exists

The CPS effect backend already runs code for a frame a handler abandons.
`src/compiler/emit_cps_ir.c` (around line 1488) gives every lifted
continuation frame (perform, join, reset, handle, await) an unwinder,
`<frame>_unw(env)`, that runs the frame's pending `defer` bodies. The DK
runtime fires it for a frame a panic abandoned (`__dk_reap_unwind`) or an
abortive handler abandoned (`__dk_abort_abandon`).

Measured 2026-12-21, flag off: `n92` with
`(defer (do (println "unwound") (vec-free v)))` after `v`'s binding prints
`unwound` twice (once per aborted call) and leaks nothing. So the mechanism
works end to end for this shape. Under the flag the same program is refused
(TUR-E0724, "an owner is moved inside a form this spike does not rewrite"):
the pass does not rewrite a `defer` that frees an owner.

## The design

Make the free of an owner live across a perform a pending unwind of the
frames after it, so the existing unwinders run it on abort:

1. **Which owners.** The ones `pin_live` sees today with `g_resume_once`
   true (`elab_ownsig.c`, the `EX_PERFORM` case and the `c_perf` callee
   case). Under `^multishot` they stay pinned (TUR-W0727): an unwinder
   there could run once per copy.
2. **How.** Instead of (or as well as) the free written at the end of the
   owner's scope, the pass registers the free as a drop-glue `defer` at the
   owner's binding (`EX_DEFER` with `is_drop_glue`, which the emitter
   already carries into the pending set). On the normal path the defer
   runs at scope exit, where the free ran before. On abort the frame's
   unwinder runs it.
3. **Moves.** An owner handed on after the perform (stored, returned,
   passed to a consumer) must not be freed by the defer. Either give the
   defer a drop flag the move clears (the direct emitter's frame defers
   have the same need), or register the defer only for owners that are
   never moved on any path after the perform, and leave the rest warned.
   The second is the cheap first step and covers `n92` and `n94`.
4. **Panic.** The same unwinders run on a panic, so an owner live across a
   perform would also be freed on a panic. Check that the panic path does
   not then free it twice where the direct emitter frees it too.

## Limits

- Only functions the CPS backend lowers have frames with unwinders. A
  function that performs and leaves the backend's subset fails to compile
  today anyway ("this effect operation has no lowering here"), so nothing is
  lost, but if that limit is lifted the direct emitter needs the same hook.
- A handler that stores its continuation and never resumes it is not
  "abandoned" when the handler returns. The frames stay reachable from
  wherever it was stored, and are freed only if that holder frees them.
  The warning stays for this case.

## What the warning does not see yet

TUR-W0730 (run 43) is said where an owner is live across a perform that a
non-resuming clause may handle. Not covered, each a leak with no warning:

- **An abortive `shift`** (`(shift k 0)`, a body that never calls `k`):
  `abort_scan` reads handle forms and handler values only. A perform site
  inside a shift's delimited body is warned only if some handler clause
  in the program may abort. The same check as `clause_resumes`, over the
  shift's `k`, would cover it.
- **The fuzzer's check is coarse.** `owned-fuzz.py` counts a leaking
  program as warned when it has any leak warning, so an unwarned abort
  leak in a program with another warning passes. With `warn_abort`
  disabled it caught 1 of 80 programs. A per-name check (the owners the
  warning names against the bytes the abort leaks) would be exact.
- **Handler values** are counted (every effect), but a handler value whose
  clause does not resume does not run compiled today:
  [handler-value-clause-without-resume-unhandled-effect](../reported/handler-value-clause-without-resume-unhandled-effect.md).

## Evidence to collect

- `n92`, `n94`, and new probes: an aborting `Fail` under nested handlers;
  an owner moved after the perform on one path only; an owner that is a
  struct holding a vector and a lambda; a perform inside a loop.
- `owned-fuzz.py` with an aborting clause in its handlers (see the report):
  the leak should go from LEAK-WARNED to CLEAN.
- The spike's score, its probes, and `tests/run.sh` with the flag off, each
  unchanged apart from the probes above.
