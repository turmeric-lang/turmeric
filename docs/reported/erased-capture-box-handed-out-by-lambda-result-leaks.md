# erased-capture-box-handed-out-by-lambda-result-leaks

Severity: low (a leak of one heap box per call; it was a use-after-free
until 2026-12-13). Inside a generic, a lambda captures a value of a type
variable `A`. A specialization at a by-value struct heap-boxes the struct
into the env's carrier field (`__tur_cbox`). The env's glue frees that box
(`erased-capture-aggregate-box-never-freed`) only when the lambda returns a
scalar. Any other result may hand the box out, as in `(fn [] : (Option A)
(Some x))`, so the box is left to leak there.

> Status: narrowed 2026-12-15. The repro is fixed, and so is a match on a
> call of a let-bound lambda that hands out its capture. Open: an erased
> thunk path that does NOT hand the capture out (`(if c (Some x) (None))` on
> the `None` arm), and a thunk whose tail is anything but constructors over
> captures (below).

## Repro

```turmeric
(defstruct Pt [x : int y : int])
(defn spawn-some [A] [x : A] : int
  (match (await (async (fn [] : (Option A) (Some x))))
    (Some v) 1
    (None) 0))
(defn main [] : int
  (println (spawn-some (Pt 1 2)))
  0)
```

Built with ASan, this leaks the 16-byte `Pt` box. Before the scalar gate,
the spawn's env glue freed it when the fiber finished, and the await then
read the payload out of the freed box. `tur jit` under ASan reported a
heap-use-after-free, and the macOS JIT leg printed a wrong answer for
`generic-spawn-of-tyvar-sum-lambda`.

## Root cause

The lambda is emitted once, against the base layout, where `x` is a carrier
word. `(Some x)` stores that word, which is the box, as the payload. So the
result aliases the env's box, and only the caller's read of the result can
tell when the box is dead. The gate is in the closure fill in
`src/compiler/emit_expr.c` (`cbox_fields`, `res_holds`).

## Fix directions

1. Copy the box when the lambda hands the capture into its result: the
   carrier payload then owns a box of its own, and the env glue keeps
   freeing its box.
2. Or make the result's reader free the box: the await's binder of a
   by-value payload copies the struct out, and could free the payload box
   once it has.

## What is fixed (2026-12-15)

Three pieces, each found by the repro or its neighbours:

- **The erased thunk's sum node.** `__fn_N` returns a carrier `Option` node
  it minted; the async wrapper (`__async_wrap_N`, `src/compiler/emit_expr.c`)
  copied it into the box the future holds and dropped the node. It now frees
  the node after the copy when the thunk's body mints its sum
  (`async_thunk_mints_sum`). A lambda that captures nothing reaches the
  spawn as the name it was hoisted to; that name is read through its fn
  binding too (2026-12-15), so `(async (fn [] : (Result A cstr) (Err
  "bad")))` no longer leaks its node -- `await-of-applied-tyvar-payload` now
  runs under the leak check.
- **The captured box.** `await_open_thunk_hands_capture_box`
  (`emit_expr.c`): when the erased thunk's tail is a constructor over
  distinct captures that are plain structs at this monomorph (and scalars or
  literals), or an `if` whose condition names no aggregate capture and whose
  arms are such tails, the payload box IS the env's `__tur_cbox` -- which the
  env glue leaves alone (the `res_holds` gate) -- and the thunk runs once. So
  the await's reader owns it, as for a minted sum: the match's arm-top free
  and the let's scope-exit free accept it. The CPS IR now hands the emitter
  any await of a spawn written at it as `fresh_scrut` (`cps_ir.c`,
  `build_direct_match_term`); each consumer asks its own question of it.
- **A let-bound lambda's call.** `(let [f (fn [] : (Option A) (Some x))]
  (match (f) ...))` minted the payload at the monomorph's layout, but
  `call_returns_fresh_sum_box_as` (`src/compiler/elab_fns.c`) asked the local
  `f`, not the lambda behind it (`closure_fn_binding`). It now asks the
  lambda, as the argument case beside it already did.

Fixture `erased-capture-box-handed-out-by-lambda-result-freed` (leak-check),
and `generic-spawn-of-tyvar-sum-lambda` now runs under the leak check too.

Left: on an arm of the erased thunk that does not hand the capture out, its
box has no owner (the glue cannot know which arm ran); a thunk whose tail
does more than construct (a call, a `match`, a `let`) keeps the old leak.
