# A sum of closures in a performing function leaks its closure when it crosses a signature or is captured, reassigned or aliased

> Status: **resolved 2026-12-13** (archived). The three signature shapes
> the repro names (`run1`, `run2`, `run3`) are fixed: see "Fixed: crossing a
> signature". The three shapes inside one function -- a lambda that
> captures the sum, a `^mut` local reassigned, and an alias -- are fixed on
> both paths: see "Fixed: captured, reassigned, aliased". Fixing the `^mut`
> shape closed a use-after-free on the direct path. What is left moved to
> [sum-closure-payload-never-dropped](../reported/sum-closure-payload-never-dropped.md)
> (items 6 and 7).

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

Three more shapes inside one performing function leaked one closure a call,
the same for `Box` and for `Option` (fixed 2026-12-13, below):

- **A lambda that captures the sum.**
  `(let [o (B ..) g (fn [y : int] : int (match o (B h) (h y) (E) 0)) j (perform (Ask))] (g j))`
  leaks 24 B.
- **A `^mut` local reassigned after the perform.**
  `(set! o (B ..))` leaks the replaced closure (32 B).
- **An alias.** `(let [.. o (B ..) p o] (match p ..))` leaks 32 B.

The report said that each of these has an owner on the direct path. It
did not: all three leaked there too, and the `^mut` shape was worse there.

## Fixed: captured, reassigned, aliased (2026-12-13)

All three are dropped on both paths: at scope exit on the direct path, and
through the entry boundary's reap list in a performing function, under a
one-shot or a multi-shot resume. The question is still
`let_binding_sum_closure_freeable` (`src/compiler/emit_expr.c`), asked as
before for the CPS reap.

- **An alias**, `(let [o (B ..) p o] (match p ..))`. When neither name is
  reassigned, both always name one value. Every later use of `p` is asked the
  question `o`'s uses are, in a sibling binding or a nested `let`
  (`scp_alias_binding_confined`). `p`'s var init is no fresh sum, so `p` drops
  nothing, and `o`'s drop stays the one owner.
- **A lambda that captures the sum** and that the `let` only calls,
  `(let [o (B ..) g (fn [y] (match o (B h) (h y) (E) 0))] (g 1))`. The body
  must keep nothing of the sum (the same payload walk), and the lambda must
  be only called (`let_lambda_only_called`, `src/compiler/emit_core.c`).
  Its env holds a copy of the sum, and the env's glue frees only its box, so
  `o`'s drop is still the one release. On the direct path the lambda must
  not suspend. In reap mode a `perform` in its scope is no escape
  (`esc_perform_ok_swap`), as for the vsp twin.
- **A `^mut` local** (`scp_mut_stores_ok`). Every `set!` of it must store a
  value that owns fresh closures, the way the init does
  (`scp_value_owns_fresh`: a constructor over a closure literal, a fresh
  call, or an `if` / `match` / `do` of them). Each such store on the direct
  path frees the closure it replaces, once the new value is in a temp
  (`emit_set_stmt`, through the value-struct store registry, kind 1). In a
  performing function the replaced closure is already on the reap list, so
  the store registers the new one (kind 2, `emit_scp_set_reap_store`). cps_ir
  hoists a stored value that needs a temp (`set_value_hoisted`), so the
  rewritten `set!` now records the original value (`set_.hoisted_from`) for
  that question. A store frees what it replaces, so the old closure must be
  dead there. The local is refused when a store sits in the arm of a `match`
  on it whose closure binder the arm names (a binder it never names holds
  nothing anyone reads), or when a `let` binds a projection of it
  (`(unwrap o)`) and it is stored at all.

**Use-after-free found and fixed on the way.** Before this change, the direct
path's drop admitted a `^mut` local without looking at its stores. In
`(defn f [k : int ^borrow q : Box] (let [^mut o (B (fn ..))] (set! o q) (match
o ..)))`, the scope drop then freed the caller's closure. Under ASan that is a
heap-use-after-free on the caller's next use of `q`; without a sanitizer the
program aborts. The stores rule above now refuses that local (it leaks its
own closure instead: item 7 of the open report).

Pinned by `sum-closure-local-alias-capture-mut-freed` (leak-checked: each
shape on both paths, 50 direct turns, one-shot and multi-shot resumes) and
`sum-closure-local-alias-capture-mut-kept` (values: the must-keep shapes,
each after the heap is reused, the `^borrow` store among them).
`sum-closure-payload-kept`'s `aliased` is dropped now; it stays there as a
value check.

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
