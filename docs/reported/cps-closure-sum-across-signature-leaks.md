# A sum of closures in a performing function leaks its closure when it crosses a signature or is captured, reassigned or aliased

> Status: narrowed 2026-12-13. The three signature shapes the repro names
> (`run1`, `run2`, `run3`) are fixed: see "Fixed: crossing a signature"
> below. Open: the three shapes inside one performing function -- a lambda
> that captures the sum, a `^mut` local reassigned after the perform, and an
> alias.

**Severity: low (leak, 24-32 B per call).** Never a use-after-free: nothing
frees the closure, so every copy stays valid.

Flag-independent. `(Option (fn [int] int))` has always behaved this way. A user
`defdata` of closures, `(defdata Box (B (fn [int] int)) (E))`, behaves the same
way since 2026-12-05. Before then the CPS backend refused it outright, with
"this effect operation has no lowering here" (cps-byvalue-sum-of-closures-evicts,
fixed in `emit_cps_ir.c` `byval_fnfield_only_product` and `cps_ir.c`
`match_dk_ok`). Measured on `claude/friendly-cannon-u0go5s`.

## Repro

```turmeric
(defeffect Ask [] : int)
(defdata Box (B (fn [int] int)) (E))
(defn mkp [k : int] : Box
  (let [j (perform (Ask))]
    (if (> j 0) (B (fn [x : int] : int (+ x k j))) (E))))
(defn use [o : Box] : int
  (let [j (perform (Ask))]
    (match o (B h) (h j) (E) -1)))
(defn run1 [k : int] : int (match (mkp k) (B h) (h 1) (E) 0))
(defn run2 [k : int] : int (use (B (fn [x : int] : int (* x k)))))
(defn run3 [k : int] : int (let [o (mkp k)] (use o)))
```

Each of `run1` / `run2` / `run3` under a `handle` that resumes once leaks one
closure per call: 32 B, 24 B and 32 B. Replace `Box` with
`(Option (fn [int] int))`, `B` with `Some` and `E` with `None`, and the counts
are the same. Fixture `cps-byvalue-sum-of-closures-across-signature` pins the
output; it is not leak-checked.

A sum kept inside one performing function and only matched is freed. That
covers one built after or before the `perform`, matched straight or through a
`let`, under a multi-shot resume, and in a self-calling loop. Fixture
`cps-byvalue-sum-of-closures` covers those, leak-checked. So is a struct local
whose field is such a sum, `(let [w (V (B (fn ..)) 3) j (perform (Ask))] (match
(.b w) ..))` (struct-field-closure-sum-never-dropped, archived); the CPS
backend used to evict a function that builds one in place, `(V (B (fn ..)) 3)`,
until `delegate_call_atomized` bound a constructor argument of a constructor.
A `match` on a direct callee that returns the sum fresh is freed too, including
a callee the backend does not delegate (one that prints): that call is a tail
call into the join binding the scrutinee, and its cps->direct arm reaps the
closure (`emit_tailcall_sum_closure_reap`, fixture
`cps-direct-callee-sum-of-closures-freed`).

Three more shapes inside one performing function leak one closure a call, the
same for `Box` and for `Option`:

- **A lambda that captures the sum.**
  `(let [o (B ..) g (fn [y : int] : int (match o (B h) (h y) (E) 0)) j (perform (Ask))] (g j))`
  leaks 24 B.
- **A `^mut` local reassigned after the perform.**
  `(set! o (B ..))` leaks the replaced closure (32 B).
- **An alias.** `(let [.. o (B ..) p o] (match p ..))` leaks 32 B.

On the direct path each of these has an owner too.

## Fixed: crossing a signature (2026-12-13)

All three now reap the closure at the entry boundary, for `Box` and for
`Option` alike, under a multi-shot resume too. Fixture
`cps-closure-sum-across-signature-freed` (leak-checked) covers them, with a
callee that keeps the sum in a global as the counter-case.
`cps-byvalue-sum-of-closures-across-signature` is leak-checked now as well.

- **`run1` / `run3`: a result delivered to a join.** Both are `let`s: `run3`'s
  is written, and `run1`'s match scrutinee is one the elaborator binds
  (`elab_hoist_closure_sum_scrutinee`, `__sc_N`). cps_ir already named that
  `let` on the tail call (`tailcall.sum_let`), but the emitter read it only on
  the cps->direct arm. The cps->cps heap join (`emit_letcont`) now hands it
  to the join's lifted function too (`g_lh_x_let`, with `g_lh_x_let_join`).
  After the slot load, that function asks the direct emitter's question
  (`emit_let_binding_sum_closure_freeable`) and registers the live arm's
  closure with `__dk_reap_closure_once`
  (`emit_sum_closure_payload_reap_once`, `emit_expr.c`).
- **`run2`: a fresh constructor handed to a performing callee.** The
  elaborator already binds it to a temp (`elab_call_bind_csum_args`), and
  the temp's `let` asks the callee whether it keeps the payload
  (`fn_param_keeps_no_payload_closure`).
- **The two callee questions refused any body that performs.** They are
  `fn_param_keeps_no_payload_closure` for `use` and
  `fn_returns_fresh_sum_closure` for `mkp`. `expr_subtree_has_inline_c`
  reads a `perform` as inline C, and `fndef_cannot_suspend` is required
  besides. Both are right for the direct emitter, which frees right after
  the call. The entry-boundary reap (`g_scp_reap_mode`) waits for every
  resume instead, so in that mode neither gate applies: a `perform` is
  emitter code (`expr_subtree_has_inline_c_cps`). Each mode keeps its own
  memo (`FnDef.sumcl_known_cps` / `sumcl_nonretain_cps` /
  `sumcl_fresh_cps`), so the direct path's answers are unchanged.

A second delivery of the same closure (a multi-shot resume inside the callee
after it built the sum) registers once. Such a sum is TUR-E0500 anyway: a
unique value live across a multi-shot perform.

## Root cause

On the direct path the closure has an owner at each of these points:

- a `match` on a fresh call frees the live arm's closure (fresh scrutinee);
- a fresh constructor handed to a reading callee is dropped after the call;
- a `let`-bound sum is dropped at scope exit.

On the CPS path each of these is a cps->cps call:

- `run1`'s match runs in the heap join that `mkp` delivers to, on the join's
  parameter rather than a call, so the fresh-scrutinee free never applies.
- `run2`'s call to `use` is a tail call, with nothing after it to drop the
  argument.
- `run3`'s `o` is a `let` whose scope ends in that same tail call.

## Fix directions

- `run1`: when a join's parameter is the result of a cps->cps call whose
  callee returns a fresh sum (`owned_returns_fresh_sum`, or the direct path's
  `emit_call_returns_fresh_sum_box` reading), mark the match on it as owning
  its scrutinee. Register the free through the entry boundary's reap once
  (`__dk_reap_closure_once`), as a multi-shot resume delivers the join again.
- `run2` / `run3`: register the argument's closure with the reap list before
  the tail call, as `emit_sum_let_closure_reap` does for a `let` whose uses
  only invoke the arm binder. This needs the callee to be known not to keep
  the closure, which is the same non-retain question the direct path asks.
