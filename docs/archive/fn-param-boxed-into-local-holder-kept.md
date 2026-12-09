# A fn parameter boxed into a local holder reads as retained

> **RESOLVED 2026-12-05.** All three repros, and a single-constructor
> `defdata` holder taken apart by `match`, free the caller's closure and the
> box; see "Resolution" below.  The holder handed back to the caller (the
> last section) is still open, as
> [fn-param-boxed-into-returned-holder-kept](../reported/fn-param-boxed-into-returned-holder-kept.md).

**Severity: low (leak, 24-56 B per call).** A function puts its `(fn ...)`
parameter `f` into a holder that never leaves it, by way of a box: a
`let`-bound `Some`, or a fn-value join stored in a struct's fn field. It only
calls what it put there. The caller keeps the closure it passed, and the
plain-`Some` case also leaks the box.

Found 2026-11-28, measuring the fn-value join branch after merging `main` at
`49aaedc3`.
[let-bound-closure-shared-with-fnfield-struct-leaks](../archive/let-bound-closure-shared-with-fnfield-struct-leaks.md)
(resolved on `main`) frees a closure passed to `(let [s (H 1 f)] ...)`:
`main`'s holder relaxation in the escape walk sees `f` stored bare. It does
not see `f` once it is boxed first.

## Repros

Each is called 50 times from a loop, with a let-bound capturing closure:

```turmeric
(defn s1 [f : (fn [int] int)] : int
  (let [o (Some f)]
    (match o (Some h) (h 10) (None) 0)))
```

- **A let-bound `Some` over the parameter.** `(Some f)` boxes `f` for the
  type-variable slot (EX_POLY_TO_FAT). The sum-wrapped rule
  (`mark_sum_wrapped_boxes_stack`, `elab_call.c`) puts that box on the stack
  only when the scrutinee is written in place. Held in a local, it is not
  asked. Leaks 2800 B in 100 allocations per 50 calls: the 32 B box and the
  caller's 24 B env. On `main` at `5aebfd41`, the same.
- **A join in the `Some`**, `(let [o (Some (if c f a2))] ...)`. The join's
  box is dropped (`sum_payload_join_owned`), but the caller's closure is
  kept: 1200 B in 50 allocations. A join in a `Some` did not work on `main`.
- **A join in a struct's fn field**,
  `(let [s (H 1 (if c f a2))] ((.h s) 10))`. The struct owns and drops the
  join's box, but the caller's closure is kept: 1200 B in 50 allocations.
  The holder mask (`esc_holder_mask_x`, `emit_core.c`) looks for an argument
  that peels to `f` itself, and a join does not. This form did not work on
  `main`.

## Fix directions

- Let `esc_holder_mask_x` count a join argument whose leaves include a box of
  `b` (`esc_join_leaf_boxes`), as it counts `EX_POLY_TO_FAT(b)`. The join's
  box is fresh and the struct owns it (`fnfield_closure_owned`), so it dies
  with the holder.
- For the sum local, run the sum-wrapped stack marking from the let
  elaboration, as `(let [f (ident d)] ...)` already does for the passthrough
  rule: the local is only matched, and every arm only invokes its binder.

## Resolution (2026-12-05)

- **The sum local.** A let binding over a constructor (or a callee that only
  puts the parameter in its result) whose local is only ever the scrutinee of
  a `match` whose arms only invoke what they bind (`sum_local_only_matched`,
  `emit_core.c`) gives the parameter's box the stack, as the scrutinee written
  in place already did (`mark_sum_local_boxes_stack`, `elab_call.c`, called
  from the let elaboration).  The box under a constructor field's cast is
  found too (`sum_ctor_arg_box`), and a plain scalar binder beside the closure
  (`n` in `(Hd n h)`) no longer reads as the box escaping.
- **The caller's closure.** The escape walk treats a stack box of `b`
  (`stack_ok`, not `owns_env`) as holding `b` no longer than its scope, so the
  callee's non-retaining bit stays set and the caller frees its closure.
- **A join in a holder.** A join whose leaves box `b`
  (`esc_join_held_only`) puts `b` in a struct field the way a bare `b` does
  (`esc_alias_struct_init`), and a sum constructor over one -- let-bound and
  only matched, or the scrutinee written in place -- is walked without it.
- **A `defdata` holder.** A `match` on a struct alias registers each closure
  binder as a closure alias (`esc_match_destructures_alias`), as `(.h p)`
  does.
- **Found on the way:** a one-arm `match` yielding a closure binder,
  `(let [g (match p (Hd _ h) h)] (g 1))`, was typed as a bare function, so
  the let called the field's fat box as a code pointer -- a SIGSEGV on both
  engines (pre-existing).  The match is now re-typed `boxed` as a `do` or
  `let` tail is (`elab_fn_tail_carrier_to_fat`).

Fixtures: `fn-param-boxed-into-local-holder-freed` (leak-checked),
`fn-value-one-arm-match-keeps-box`, and `fn-value-join-box-reclaimed`, whose
`p-ctor` and `s-par` now take a capturing closure.

## Related: the holder is returned (2026-12-05)

`(defn mk [f : (fn [int] int)] : Box (B f))` -- the parameter boxed into a
constructor's fn field and the holder handed back -- is the same box seen
from the caller: the returned `Box` is not a fresh closure sum (its closure
is the caller's), so `(match (mk (fn ...)) ...)` drops nothing, and the box
(32 B) and a capturing caller's env (24 B) leak per call. Never a
use-after-free: the caller keeps its closure alive. The generic field,
`(defdata Box [A] (B (fn [A] A)) ..)`, behaves the same since
generic-ctor-fn-field-takes-fn-param (it used to be TUR-E0001). A fix would
mark the poly-to-fat box as the holder's own (freeing only the box, which a
NULL drop header already does) and leave the env to the caller.
