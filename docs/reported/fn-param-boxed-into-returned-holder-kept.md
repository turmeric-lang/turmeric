# A fn parameter boxed into a holder that leaves its let keeps the box

**Severity: low (leak, 24-56 B per call).** Never a use-after-free: the
caller keeps its closure alive, and the box is simply never freed.

**Narrowed 2026-12-05.** The two shapes this report was filed for are fixed
(fixture `fn-param-boxed-into-returned-holder-freed`), and so is a lambda
written at the factory call (`fn-param-lambda-at-sum-factory-freed`):

- A factory that only re-packs its parameter into the sum it returns,
  `(defn mk [f : (fn [int] int)] : Box (B f))`, through `if` / `match` tails
  too, and for a generic `(GBox int)`. A caller's sum local or match scrutinee
  of `(mk cl)` that is only matched by arms that only invoke what they bind
  frees the box (`sum_payload_param_repack`, `call_repacks_sole_arg` in
  emit_expr.c). The caller's escape walk no longer counts that local as
  keeping `cl` (`esc_sum_holder_call_args` in emit_core.c), so `cl` is freed
  when its own `let` ends.
- A closure taken out by a `match` and let-bound,
  `(let [p (Hd 3 f) g (match p (Hd _ h) h (Hn) f)] (g 1))`. When `g` is only
  invoked, the arm hands `p`'s box to a binding that dies with the `let`, so
  the box lives on the stack (`sum_local_match_hands_binder`,
  `mark_sum_local_boxes_stack`). The match may sit under `if` / `do` / `let`
  tails in `g`'s init.
- A lambda written at the factory call,
  `(match (mk (fn [x : int] : int (+ x k))) (B h) (h 1) (E) 0)`. A factory
  whose closure parameter appears only as a tail constructor's argument of a
  by-value sum (`sum_call_takes_closure_arg` in emit_expr.c) writes that
  re-pack box with the named `__tur_polybox_drop` header
  (`sum_mark_tail_repack_boxes` in elab_forms.c). After the call, the caller
  hands the lambda's env to whichever constructor's box holds it
  (`__tur_polybox_adopt`, tag-dispatched in `adopt_pending_drain`), as the
  struct path does. Whoever frees the sum's closure then frees the lambda.
  `(P f f)` puts one env in two boxes, so neither adopts it: it leaks rather
  than being freed twice (`fn-param-lambda-at-sum-factory-kept`).

Split out of
[fn-param-boxed-into-local-holder-kept](../archive/fn-param-boxed-into-local-holder-kept.md)
(resolved 2026-12-05). Measured on `claude/friendly-cannon-u0go5s`.

## What remains

Each repro runs 50 times (20 for the second) from a loop with a capturing
closure.

- **A join that mixes a handed-out binder with a fresh box.**
  `(let [p (Hd 3 f) g (if c (match p (Hd _ h) h (Hn) f) f2)] (g 1))`. `p`'s
  box is on the stack now, but `g` does not own the `f2` arm's box, because
  `fn_join_leaves_fresh` refuses the `h` leaf. 800 B in 25 allocations.
- **The holder handed further out.** A function that returns its sum local
  `(let [cl (fn ...) o (mk cl)] o)`, matched by its caller. The box and the
  env both leak: 1120 B in 40 allocations.

## Fix directions

- Mixed join: a leaf that is a binder of a match on a sum local whose box is
  a stack box (keep header) is safe to drop through. Teach
  `fn_join_leaves_fresh` that leaf, and stop the CPS path, where such a box
  is malloc'd and reaped, from reaping it twice.
- Handed further: needs the same adoption, done by the function that returns
  the holder.
