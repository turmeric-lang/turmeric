# owned-pass-stale-current-function

**RESOLVED 2026-12-16** (found and fixed in the same change).

Severity: low as found (a leak, `--enable=owned-containers` only). The same
mistake could also cause a use after free (see "What a stale name could do").
The owned pass in `src/compiler/elab_owned.c` keeps the function being
elaborated in a file-level `g_ov_cur_fn`. Its walks use that name to tell a
self call (a back edge, a fact still being inferred) apart from a call to
another function. Some entry points ran those walks while `g_ov_cur_fn`
still named whichever function the last check had run in. So the answer
depended on which function happened to be elaborated before.

## Repro

```turmeric
(defn ro [o : (Option (Vec int))] : int
  (match o (Some v) (vec-len v) (None) -1))

(defn opt-local [k : int] : int
  (let [^mut o (some (vec-of 1 2))]
    (set! o (some (vec-of 1 2 3)))
    (ro o)))
```

With `--enable=owned-containers`, the `^mut` local's `set!` should free the
Vec it replaces, and the scope should free the last one. But
`ov_mut_optc_local` ran its tail-use test (`ov_scope_has_tail_use_later` ->
`ov_tail_backedge`) before it set `g_ov_cur_fn`. The name it compared against
was still `ro`, the function checked just before. So `(ro o)` read as a
self call, the local was declined, and both Vecs leaked on every call.
Define `ro` after `opt-local` and nothing leaks. `ov_mut_dsum_local` (a
`^mut` deep-sum local) had the same ordering. With the reader defined right
before each function, the fixture below leaked 2296 B in 82 allocations
over 20 calls of each.

## Root cause

`g_ov_cur_fn` was set only by the pass's own entry points that happened to
need it, and only at the point where the code author thought it was read.
These read it:

- `ov_returns_call_alias`
- `ov_tail_mentions`
- `ov_tail_backedge`
- `ov_fresh` (its self-call branches)
- `ov_ralias_local`

They are reached from many entry points, and those ran with whatever value
the last setter left.

## What a stale name could do

A stale name can be wrong in two ways:

- **It names the callee.** A call to another function reads as a self
  call. The pass declines a back edge it thinks it sees, so a value is not
  freed. That is a leak, and it is what the repro shows.
- **It names an unrelated function.** A real self call is missed.
  - `ov_tail_mentions` misses the back edge. The emitter has its own guard
    for this case.
  - `ov_fresh` could read a fact of the current function that is still
    being inferred as if it were final, and hand off a value that is still
    held. That could free a value that is still in use.

No repro of the second case was found. It needs the walk to run while the
name is stale and a self call to sit where the fact is consulted.

## Fix

- `ov_mut_optc_local` and `ov_mut_dsum_local` set `g_ov_cur_fn` before
  their tail test.
- A macro `OV_ENTER(e)` sets `g_ov_cur_fn = e->current_fn_name`. It is the
  first statement of every entry point the elaborator calls while it
  elaborates a function body (24 of them, `elab_owned_param_handoff`
  through `elab_owned_hoist_fresh_args`).
- `elab_owned_stamp_self_tail_drops` runs after `elab_fns.c` has cleared
  `current_fn_name`. It takes the name from the binding it is given
  (`b->name`) instead.
- The post-passes (`resolve_tentative_lends`, `reinfer_forward`,
  `check_reads`, ...) are left alone. They run over the whole module after
  elaboration and set the name per function themselves.

## Pinned by

`tests/fixtures/owned-mut-local-tail-call-after-callee` (flag on,
leak-checked). It has three `^mut` locals: an optional container, a deep
sum and a container sum. Each is read in tail position by a function
defined right before it. Expected output `3 16 2 420`, with no leak.
