# self-tail-call-fresh-container-leaks

Severity: medium (one container leaked per turn of a recursive loop that
threads a persistent map or a fresh vec through its own parameter, under
`--enable=owned-containers`). Resolved 2026-12-06.

Found while probing evaluators that thread an environment by value under
owned-containers-plan P5.

## Repro

```turmeric
(defn rec [m : (Map int int) n : int] : int
  (if (= n 0) (map-count m) (rec (map-assoc m n n) (- n 1))))

(defn ev [env : (Map cstr int) e : &Ex] : int
  (match @e
    ...
    (Let x v body) (let [xv (ev env &v)]
                     (ev (map-assoc env x xv) &body))))
```

`(rec (map-new) 3)` printed 3 and leaked the three maps the loop built. An
evaluator that extends its environment in a self call leaked one map per
`Let`.

## Cause

A fresh container passed straight to a call is freed after the call by the
fresh-argument hoist (`elab_owned_hoist_fresh_args`). The hoist skipped two
kinds of call:

- **A self call.** The callee's facts are the body being elaborated, so its
  lend masks are not final at the call.
- **A tail call.** `tco_mark` lowers a self tail call to a back edge, so there
  is no "after the call" for a free to run in.

## Fix

Once the masks are final (`elab_owned_stamp_self_tail_drops`,
`src/compiler/elab_owned.c`), every self call in the body is walked:

- **A self call that is not a back edge** -- it is not in tail position, or
  it hands on a borrow into this activation (`&body`, which `tco_mark`
  refuses to loop on) -- gets the hoist the base rule gives any other call:
  `(let [__ov_arg_N (map-assoc env x xv)] (do CALL drop))`.
- **A self tail call** marks each fresh argument handed to a container
  parameter the body lends (`owned_tco_fresh`), provided:
  - the elements own nothing;
  - the parameter is never `set!`;
  - no other argument can hold the container.

  The parameter is then **loop-owned**. Its function carries
  `owned_tco_mask` and a drop per parameter. The emitter reuses the loop-owned
  flag built for Option boxes
  ([fresh-option-arg-to-tail-self-call-loop-leaks](fresh-option-arg-to-tail-self-call-loop-leaks.md)):
  `tco_owned_params` and `tco_ct_param` in `src/compiler/emit_fns.c` keep one
  flag per loop-owned parameter, `__tur_lown_i`:

  - The flag is false on entry, because the first turn's argument belongs to
    the caller.
  - A back edge that hands a fresh container frees the old one if the flag is
    set, then sets the flag.
  - A back edge that passes the parameter on unchanged keeps both the
    container and the flag.
  - A back edge that hands anything else clears the flag and frees nothing.
  - Every return frees what the parameter holds while the flag is set.

A global or a caller's local handed to the parameter is never freed. A map
that a global argument replaces in the parameter is left unfreed: a safe
leak, not a use-after-free (`owned-self-tail-call-global-arg`). The same
applies when a second argument also receives the parameter (`(r2 (map-assoc m
n n) m ...)`). The interpreter frees nothing here and needs no change.

## Fixtures

All of these run under `--enable=owned-containers`, on both engines:

- `owned-self-tail-call-fresh-container` (leak-checked) -- Map, with:
  - one arm rebuilding and the other passing the map on;
  - a let alias;
  - `^tailcall`;
  - the caller's map read after the call.
- `owned-self-tail-call-fresh-container-kinds` (leak-checked) -- Vec, Set and
  MutableMap; a non-tail self call; a loop of 300000 turns that must keep its
  back edge.
- `owned-self-tail-call-env-evaluator` (leak-checked) -- the evaluator, whose
  self call lends a match binder and so is hoisted.
- `owned-self-tail-call-global-arg` -- a global handed to the parameter.
