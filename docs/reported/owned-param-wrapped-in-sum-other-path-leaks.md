# owned-param-wrapped-in-sum-other-path-leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/owned-param-wrapped-in-sum-other-path-leaks.0.tur` leaks 336 B with no flag, leaks 224 B with `owned-containers` and runs clean with `owned-sig`. Of the 6 fixtures this report names, built with `owned-sig` and none of their own flags: 3 run clean, 3 are refused. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh owned-param-wrapped-in-sum-other-path-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

Severity: low (a leak under `--enable=owned-containers`, never an early free).
Found 2026-12-06, beside
[owned-param-wrapped-in-sum-leaks](../archive/owned-param-wrapped-in-sum-leaks.md).
Narrowed 2026-12-09 and 2026-12-12 (the local handed in: all its shapes but `^mut`; a fresh argument held one struct deep).

A function that wraps its container parameter in its value on one path
(`owned_wrap_param_mask`) frees nothing on the paths that do not wrap it. Since
2026-12-09 a caller that hands it a FRESH container frees the argument after
the call unless the value holds it (`ov_wrap_guard_drop`, fixture
`owned-param-wrapped-in-sum-other-path`). The local handed in is covered
since 2026-12-12 (below), and a fresh argument held one struct deep; the rest of the last two shapes still leaks.

**A local handed in -- fixed for a plain local.** Since 2026-12-12 a
local handed to such a function and matched in place, bound to a later local
(`r (wrap v)`, or `r (do (fill v 4) (wrap v))`) or discarded is lent: the call's value is a view of the local,
so the local's scope frees it (`ov_wrap_view_call`, fixture
`owned-wrapped-local-view-dropped`). Without the flag nothing frees a
container local at all, so the shape leaks there as every such local does.
Since 2026-12-12 too, a `let` whose value is the call itself, `(let [v
(vec-of 1 2 3)] (wrap v))`, or a later local bound to it, `(let [v .. r
(wrap v)] .. r)`, hands the local on where the value holds it and
frees it where it does not (`ov_wrap_tail_handoff`, a guard on the value's
words), and the value is fresh where the local was built fresh
(`ov_let_wrap_tail_fresh`; fixture `owned-wrapped-local-tail-handed`).
So does a `let` whose value matches the view, `(match (wrap v) (Ok es) es
(Err e) (vec-new))`: the arm whose value is the binder hands the local on,
the others free it after their value (`ov_hand_leaves`, `ov_cond_handoff`),
and the value is fresh (`ov_view_binder_local`; fixture
`owned-wrapped-local-arm-handed`). And a value that is the view on one
branch only, `(if bad (Err "small") (wrap v))`, frees the local under a guard
on that leaf and on the other leaves (`ov_hand_leaves`' view leaves,
`ov_view_leaf_local`; fixture `owned-wrapped-local-branch-handed`).

All of this is for a plain local: a `^mut` one is left alone, and leaks
as before.

**A value that holds the container below its constructor's fields --
fixed one struct deep for a fresh argument.** Since 2026-12-12 a guard built
for a fresh argument compares through a by-value struct field whose own
fields are the argument's type or hold no container: in `(Option Box)` with
`(defstruct Box [xs : (Vec int) n : int])` the arm reads `(. b xs)` into a
local the guard compares (`ov_wrap_nested_fields`, `g_ov_wrap_nested`,
`ov_wrap_guard_drop`). The hoisted call stays a fresh sum box to the base
drop: `emit_unhoist_owned_args` looks through the `__ov_res_N` binding, and
`fresh_let_binding_returned` skips the guard's defer (fixture
`owned-param-wrapped-in-struct-other-path`). Still leaking: a local handed
in whose value holds it inside a struct (the view walk follows a binder of
the argument's own type only), a struct two deep, a field of another
container type that could hold the argument as an element, and an argument
whose own elements could hold a container (`ov_wrap_res_def`). A user
`defdata` carried as a heap word, `(defdata Shape (Boxed Box) (Bare (Vec
int)) (Nothing))`, frees the argument now but leaks its own boxes, as it
did before.

**A callee whose facts are not final at the call**, such as a mutual-recursion
cycle (`ping`/`pong`) or one defined after its caller. The guard would free
an argument that a later inference finds the callee keeps, so it is not
built.

## Cause

The callee drops a parameter on the paths that do not move it only when the
parameter is consumed (`own_consumed_param`, `ov_move_handoff`): its callers
then owe it an owner, and R1 checks each call. A constructor in the function's
value is not a move into an owner, so the wrapped parameter is not consumed.
The caller-side guard covers the fresh argument; nothing yet covers the rest.

## Fix directions

- For the struct-nested value: compare through the struct's container
  leaves (`ov_struct_leaves`) as the sum-place free reads them.
- For a cycle: build the guard after the cycle's re-inference settles (the
  hoist runs during elaboration, before it).
