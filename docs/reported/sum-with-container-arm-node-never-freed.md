# A sum with a container in an arm leaks every let-bound node

> **Under `--enable=owned-sig`** (measured 2027-01-02; `owned-sig` replaced
> `owned-containers`, which was removed on 2027-01-01): `tools/spike/reports/sum-with-container-arm-node-never-freed.0.tur` runs clean with no flag and runs clean with `owned-sig`. Of the 26 fixtures this report names, built with `owned-sig` and none of their own flags: 14 run clean, 12 are refused. **Still open.** Run it again with
> `bash tools/spike/owned-reports.sh sum-with-container-arm-node-never-freed`; the table of 2026-12-24, which still had a column for the removed flag, is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

**Severity: low since 2026-12-09 (was medium): what is left is under
`--enable=owned-containers` only -- see the last status.** Originally
flag-independent, the compiled path. Found 2026-12-03 while scoping
owned-containers-plan P7 (a global that is a sum carrying a container).

A `defdata` whose constructors are all scalars is a by-value struct, and a
let-bound value of it costs nothing. Give one constructor a container field
-- `(Drag (Vec int) int)` -- and the whole type moves to the malloc'd
carrier: every constructor call, `(Pick n)` included, `malloc`s a node
(`ctor_Mode_Pick`), and a node bound by `let` is never freed. A function
that builds one per call leaks 24 B per call.

## Repro

```turmeric
(defdata Mode (Idle) (Drag (Vec int) int) (Pick int))
(defn mk [n : int] : int
  (let [p (Pick n)]
    (match p (Pick k) k (Idle) 0 (Drag v k) 0)))
(defn main [] : int
  (println (mk 3))
  0)
```

ASan (`detect_leaks=1`): 24 bytes in 1 allocation, from `ctor_Mode_Pick`.
Drop the `Drag` constructor and the same program allocates nothing: `Mode`
is the by-value `tur_adt_Mode` and `(Pick n)` a stack value.

## Root cause

`adt_sr1_sum_candidate` (`src/compiler/types.c`) admits a sum to the
by-value representation only when every constructor field is a scalar, a
cstr or a closed ADT/struct -- never an application such as `(Vec int)`. A
sum it refuses rides the int64 carrier as a heap node, and nothing owns a
let-bound node: the scope-exit drops cover by-value structs and the
containers the owned-containers flag tracks, not a carrier sum's box. The
same family as
[carrier-sum-option-boxes-have-no-owner](carrier-sum-option-boxes-have-no-owner.md),
which covers the Option/Result builders' cells, not a user `defdata`'s
nodes.

## Fix directions

- Admit a container field to the by-value representation: a `Vec`,
  `MutableMap`, `Map` or `Set` is a pointer word, so `(Drag (Vec int) int)`
  fits the union as well as `(Pick int)` does. Whoever owns the container is
  a separate question (the owned-containers plan's), not the node's.
- Or free a let-bound carrier node at scope exit when the walk that proves a
  container local stays in its `let` (owned-containers P1) proves the node
  does too -- a shallow free: the container in it is not the node's.

## Status (2026-12-04)

Under `--enable=owned-containers` the repro no longer leaks: a let-bound
local of a carrier sum whose fields are plain values and containers is
dropped at scope exit, node and containers together, when its value is
fresh and the walk keeps it in the `let` (owned-containers-plan, "An
optional container or a sum of containers, local or matched"). Flag off, it
leaks as described; a node handed to a function that keeps it, or matched
under a self-recursive tail call, still leaks with the flag on.

## Status (2026-12-05)

A recursive sum of this family met a use-after-free with the flag off: on
an arm that moves the tail out, `(match l (Cons v r) r (Nil) (Nil))` over
`(defdata L (Nil) (Cons (Vec int) L))`, the own pass's shallow discharge
(`emit_own_arm_field_discharge`, `src/compiler/emit_core.c`) freed the
"box" of the by-value field it handed on -- which, on the carrier, is the
tail node itself. The discharge is now limited to by-value products, so the
tail survives; the node and the head container still leak flag-off, as
above. Fixture `carrier-sum-tail-moved-out` (leak-checked, with
`known-leak` naming this report). Under `--enable=owned-containers` the
same arm frees the rest of the node and hands the tail out
(owned-containers-plan, "A deep sum's arm hands out a sub-node").

## Status (2026-12-09)

Narrowed: **the non-recursive repro is fixed with the flag off.** A
non-recursive sum whose `TY_APP` fields are all stdlib containers is now
admitted to the by-value representation (`adt_sr1_sum_candidate`,
`src/compiler/types.c`): a container is one pointer word, so `Mode` is the
by-value `tur_adt_Mode` and `(Pick n)` a stack value, exactly like the
all-scalar twin. The repro allocates nothing; fixture
`sum-with-container-arm-byvalue` (leak-checked) leaked 48,024 B in 2,001
allocations before and is clean now.

Two cases keep the carrier, on purpose:

- **Under `--enable=owned-containers`.** The analysis models a sum carrying
  a container as a node it owns (scope-exit drops, a place's free, sub-node
  moves, R1/R2 over node reads), and admitting it by value broke 13
  `errors/owned-*` refusals and 8 owned fixtures. With the flag on the repro
  already frees its node, so the carrier stays there and graduation (P8)
  inherits it.
- **A recursive sum** (`(defdata L (Cons (Vec int) L) (Nil))`). Still leaks
  every node with the flag off, as above (`carrier-sum-tail-moved-out`).

Still open: the recursive case flag-off, and with the flag on a node handed
to a function that keeps it, or matched under a self-recursive tail call.

## Status (2026-12-09, later)

**The recursive case is fixed with the flag off too.** The gate that kept a
recursive sum with a container field on the carrier is gone: SR4 admits it
by value like every other recursive sum, so `(defdata L (Nil) (Cons (Vec
int) L))` gets the spine drop `drop_localowned_L` at scope exit. That drop
frees the spine boxes and never the container field (nothing owns a
container flag-off).

One more refusal stood in the way: the confinement walk that licenses the
spine drop (`box_uses_confined`, `src/compiler/emit_core.c`) counted a
container match binder as an alias of the spine, so a walk handing a node's
Vec to `vec-len` -- an inline-C callee no inference vouches for -- marked the
walker retaining and kept every such list alive. Flag off a container binder
is not one, exactly as a `cstr` binder already was not; under the flag it
still is.

Fixture `sum-with-container-arm-recursive-byvalue` (leak-checked): 14,328 B in
597 allocations on the carrier (`TUR_SR4_RECURSIVE_CARRIER=1`), clean by
value; the three engines agree. `carrier-sum-tail-moved-out` no longer leaks
a node either; its `known-leak` now names the owned-containers plan for the
Vecs, which nothing owns flag-off.

Still open, under `--enable=owned-containers` only (the flag keeps these sums
on the carrier, which its analysis frees): a node handed to a function that
keeps it, or matched under a self-recursive tail call.

## Status (2026-12-15)

A forced-on leak gate (every `requires.leak-check` fixture with the flag
on) found two more flag-on cases. One is fixed, one is open.

**Fixed: a node built over an earlier local of its own `let`.** `(let [v
(vec-of 1 2 3) d (Drag v 4)] (weight d))` dropped neither `d` nor `v`: only a
constructor over *fresh* containers made a carrier sum fresh
(`ov_csum_fresh`), and a container local moved into it is not fresh. It now
is when the local is bound fresh, not `^mut`, named there once and only lent
elsewhere (`ov_csum_fresh_over_locals`, `src/compiler/elab_ownsig_drops.c`), as
`(Some v)` already was (`ov_optc_fresh_over_locals`). `d`'s scope drop frees
the node and the Vec. Fixture `owned-csum-over-let-local` (leak-checked,
flag on) leaked 59,280 B in 2,203 allocations before; it is clean now.

**Open: a node whose containers someone else owns.** Under the flag a
carrier-sum node is modelled as owning its containers, so its only drop
frees both, and there is no node-only free. When the container is freed by
hand or shared between nodes, the node therefore leaks, which is the safe
direction:

- `sum-with-container-arm-byvalue`: `(let [v (vec-of 1 2 3) d (Drag v 4)]
  (println (weight d)) (vec-free v))` -- `v`'s walk sees the hand free, so
  `d` is not fresh: 24 B, the `Drag` node.
- `sum-with-container-arm-recursive-byvalue`: `mk` builds every `Cons` over
  the one Vec parameter and `run` frees it by hand: 14,328 B in 597
  allocations, the spine. A deep drop would free the shared Vec once per
  node.

Both fixtures are flag-off programs (their own comments say nothing owns the
Vec there), and both pass flag off. Fix directions: a shallow node free when
the walk shows the containers are owned elsewhere, or a refusal under the flag
of a borrowed container stored into a node that is then dropped. The second
matches how the flag already treats a container pushed into two owners
(`vec-of-tvec-eq`).

## Status (2026-12-16)

**The non-recursive half is fixed under the flag.** When a carrier-sum
local is not fresh because its node holds a container someone else owns, it
is now freed node-only. That happens when the local's own `let` built the
node with a constructor and the rest of the scope only lends the local. The
scope exit then frees the node alone, `(tur-owned-node-release d)`, and the
containers stay with their owners (`ov_csum_node_only_drop`,
`src/compiler/elab_ownsig_drops.c`). This covers `sum-with-container-arm-byvalue`
run with the flag on, a node built over a parameter's Vec, one Vec in two
nodes, and a `match` on the node. A sum that holds a closure or a node of
its own type is not covered.

**Also fixed: a fresh node read by a later binding of its `let`.** `(let [d
(Drag (vec-of 1 2) n) r (weight d)] r)` leaked the node and its Vec (80 B
per call). Passing a sum by value to a call that only reads it counts as a
move, so the scope gave up on any optional container or carrier sum moved
in a later binding's init. It now runs the same walk as for a move in the
body, which tells a lend from a move. A node handed to a function that
keeps it is still left alone. A recursive sum read by value in a later
binding, `(let [l (Cons (vec-of n) (Nil)) r (tot l)] r)`, is freed the same
way, unless the call hands back a sub-node of it (that case keeps its own
walk, `ov_part_later_init`).

Fixture `owned-csum-node-over-borrowed-container` (leak-checked, flag on;
the interpreter prints the same lines; 7728 B in 302 allocations before).

**The recursive case is fixed too, under the flag (later 2026-12-16).**
`sum-with-container-arm-recursive-byvalue` leaked its spine with the flag on,
14,328 B in 597 allocations. `mk` builds every node over the caller's Vec,
so the list is not fresh, and the deep-sum walk (`tur-owned-sum-walk`) frees
Vecs along with nodes. The fix has three parts:

- A new fact, `owned_dsum_spine_fresh` (`ov_spine_tail`). A function has it
  when every leaf of its value is a constructor, or a call of a function
  that has the fact or returns a fresh sum (itself included). Each sub-node
  argument of such a constructor must be one of those too, never a local,
  so no node is held anywhere else. The def's fields may only be
  containers, plain values, the node's own struct boxes and nodes of the
  def itself (`ov_spine_def_ok`).
- A spine-only runtime walk, `tur-owned-spine-walk` (`stdlib/vec.tur`). It
  reads the same table as `tur-owned-sum-walk` and frees the nodes and
  their struct boxes, but never a container.
- A scope drop for a deep-sum local bound to a call of such a function
  (`ov_dsum_spine_drop`). It applies when the local is not fresh and the
  rest of the scope only lends it.

The fixture now runs clean with the flag on. Fixture
`owned-dsum-spine-over-borrowed-containers` (leak-checked, flag on; the
interpreter prints the same lines; 6240 B in 260 allocations before)
covers a later binding, the body, a `match` reading the tail, a reader
taking the list by value, and a function that adds a node over a second
Vec to such a spine.

Still open, flag on:

- **A sub-node handed out of such a list.** In `(let [l (mk n v)] (match l
  (Cons x r) r (Nil) (Nil)))`, the tail leaves the scope, so nothing is
  freed. A list handed to a function that keeps it is left alone as well.
  (A list a lambda captures and calls inside the `let` is freed.)
- ~~**The shared Vec itself.**~~ Fixed 2026-12-16, below.

## Status (2026-12-16, later still)

**Fixed: the shared Vec.** In `(g v n)`, where `g` builds a node over its
parameter `v` and only reads the node -- `(let [d (Drag v n)] (weight d))`
-- the node is freed alone at `g`'s scope exit, but the parameter walk read
the constructor as a move, so `g` was taken to keep `v` and the caller
never freed a fresh Vec it handed in. A carrier-sum local built over the
parameter now holds it for the rest of its `let` when that rest only lends
the local (`ov_csum_holder`, `src/compiler/elab_ownsig_drops.c`). That walk accepts
the local's own node-only drop (`tur-owned-node-release`), which is in place
by the time the parameter is walked. A full drop of the node, which would
free the Vec, still reads as a move. Parameters only: a fresh local moved
into such a node is the node's own (`ov_csum_fresh_over_locals`).

**Fixed: a fresh node through an identity.** `(let [e (pass (Drag (vec-of
1 2) n))] (weight e))` with `(defn pass [d : D] : D d)` leaked the node and
its Vec. The call's value is its argument, so the call is fresh where the
argument is (`ov_csum_fresh`, `ov_identity_param`).

Fixture `owned-csum-node-over-param-container` (leak-checked, flag on; the
interpreter prints the same lines; 8832 B in 327 allocations before).

**Fixed: a sub-node handed out of a spine-fresh list.** `(defn tl [n v]
(let [l (mk n v)] (match l (Cons x r) r (Nil) (Nil))))` leaked `l`'s head
node, and the caller's list too, since `tl` had no fact. The take hand-off
now runs over such a local in a spine mode (`ov_dsum_spine_take`,
`g_ov_take_spine`): the arm handing out `r` frees the nodes above it
(`tur-owned-spine-walk` gained a `keep` argument), every other leaf the
whole spine, and an arm that takes a container is refused (the containers
are not the local's). The local is marked `owned_take_spine`, kept apart
from `owned_take_handoff`, which the fresh readers take for a whole value
handed on (reusing it made the caller free the Vecs too: a use-after-free).
`ov_spine_tail` then reads such an arm's sub-node binder as a spine, so a
caller of `tl` frees what it gets.

**Fixed: a spine handed straight to a reader.** `(total (mk n v))` leaked
every node: the call's argument hoist knew only fully fresh deep sums. A
call of a spine-fresh function handed to a parameter the callee lends is
now bound and its nodes walked after the call.

Fixture `owned-dsum-spine-over-borrowed-containers` gained both
(`direct`, `tails`; 12000 B in 500 allocations before, clean now; the
interpreter prints the same lines).

Still open, flag on (all four fixed in the next status):

- **A sub-sub-node** handed out by a nested `match`, `(match r (Cons y q)
  q ...)` inside the arm: the hand-off takes one level.
- **A rebuild of a non-recursive node.** `(defn bump [d : D] : D (match d
  (Drag v k) (Drag v (+ k 1)) (Stop) (Stop)))` over a fresh argument leaks
  both nodes and the Vec. The deep sum's rebuild facts (`ov_rb_infer`,
  `owned_dsum_own_param_mask`) do not cover a carrier sum.
- **A node stepped through a self-recursive tail call.** `(defn cnt [d : D
  acc : int] : int (match d (Drag v k) (if (> k 0) (cnt (Drag v (- k 1))
  ..) acc) (Stop) acc))` over a fresh argument leaks every node and the Vec.
- **A node copied to another local**, `(let [d (Drag v n) e d] (weight
  e))`: the node-only drop leaves an aliased local alone.


## Status (2026-12-16, last)

The four shapes the previous status left open are fixed, flag on, all in
`src/compiler/elab_ownsig_drops.c`.

**Fixed: a node copied to another local.** `(let [d (Drag v n) e d] (weight
e))` leaked the node. A copy is the scope walk's alias, and an alias only
lends what the drop frees, as it already did for the full drop. So the
node-only drop (`ov_csum_node_only_drop`), the spine drop
(`ov_dsum_spine_drop`) and the parameter holder (`ov_csum_holder`) no longer
give up on one.

**Fixed: a rebuild of a non-recursive node.** `(bump (Drag (vec-of 1 2) n))`
with `(defn bump [d : D] : D (match d (Drag v k) (Drag v (+ k 1)) (Stop)
(Stop)))` leaked both nodes and the Vec. A carrier-sum parameter whose node
the body never hands out, and whose bound containers go only into new nodes
of the value, is a pass-through (`owned_csum_pass_mask`, `ov_cpass_infer`).
A caller that hands such a parameter a fresh node releases the old node
alone after the call (`tur-owned-node-release`), and takes the call for fresh
when every node argument is fresh, so `(bump (bump ..))` chains. Not when
the callee lends the parameter: the full drop is right there. A `match`
whose every arm is fresh is fresh too (`ov_csum_fresh`), which is what
`bump`'s and a renewing function's value are.

**Fixed: a node built as a call argument over containers its owners keep.**
`(weight (Drag v n))` leaked the node. A constructor argument whose every
container field is a variable (`ov_csum_node_arg`), handed to a parameter
the callee lends, is bound and released after the call, with the Vecs lent
to it. A Vec parameter handed in this way stays lent, so the caller frees a
fresh one. `ov_csum_holder` also takes a node over the Vec that a
carrier-sum parameter's arm binds, `(Drag v k) (let [e (Drag v (+ k 1))]
(weight e))`.

**Fixed: a node stepped through a self-recursive call.** `(cnt (Drag v (- k
1)) ..)` inside `cnt`'s own arm leaked every node after the first. Each such
self call is rewritten after the parameter facts settle
(`elab_owned_self_node_args`, `src/compiler/elab_fns.c`) into
`(let [a (Drag ..)] (do (cnt a ..) DEFER(tur-owned-node-release a)))`. The
release is a strict tentative lend: it is emptied at program end unless `cnt`
lends that parameter, so a function that keeps the node never frees it. A
function with a node parameter never self-TCOs (`tco_params_simple` refuses
the carrier ABI), so the wrap costs no loop. A function that works after the
call (`depth`) gets the same release.

Fixture `owned-csum-node-pass-and-step` (`copied`, `bumped`, `renewed`,
`unnamed`, `stepped`, `counted`; 18144 B in 693 allocations before, clean
now; the interpreter and the flag-off build print the same lines).

**Fixed: a sub-sub-node handed out by a nested `match`.** `(match l (Cons x
r) (match r (Cons y q) q ..) ..)` leaked the local's whole tree. The take
hand-off (`ov_take_leaves`) now follows a `match` on a self-typed binder of
the arm, and on a binder of one of those at any depth. A leaf that hands one
out frees the rest of the tree with the keep walk (`tur-owned-sum-walk`'s
`keep` works at any depth), and the caller takes the value for fresh
(`ov_ds_tail`). A spine local does the same through `ov_spine_tail`
(`ov_spine_held_arm`). Fixture `owned-dsum-nested-subnode-handoff`
(`second`, `third`, `either`, `second-spine`; 25872 B in 987 allocations
before, clean now; the interpreter prints the same lines).

Still open, flag on (each leaks, none is a memory error; see the next
status for which are fixed):

- **A node local handed to a rebuild**, `(let [d (Drag (vec-of 1) n) e (bump
  d)] ..)`: the pass-through release covers a constructor or fresh call
  written as the argument, not a local.
- **A rebuild inside a self-recursive loop over a parameter**, `(defn lop
  [d : D i : int] : int (if (= i 0) (weight d) (lop (bump d) (- i 1))))`.
- **A callee that keeps a node on one path** (pushes it onto a global Vec),
  or keeps a new node over the parameter's Vec: the parameter is not lent,
  so the release is emptied, and the nodes it does not keep leak.
- **A callee defined after its caller**: its facts are not final at the
  call, so the argument hoist and the pass-through release do not fire.
- **A rebuild arm that drops a container it binds**, `(Drag v k) (Stop)`:
  the parameter is not a pass-through, and that Vec leaks.
- **A nested hand-off the take refuses**: a binder stored somewhere, or the
  sub-node put into a new node.

## Status (2026-12-16, rebuild hand-offs)

Fixed, flag on, all in `src/compiler/elab_ownsig_drops.c`:

**A node local handed to a rebuild.** `(let [d (Drag (vec-of 1 2) n) e
(bump d)] (weight e))` leaked both nodes and the Vec. Take a carrier-sum
local handed whole, as a plain variable, to a parameter that a later
binding's call rebuilds from (`ov_csum_pass_later`), lent before that call
and named nowhere after it. Its node is now released alone at scope exit.
The call is fresh over it where the local was fresh
(`ov_csum_fresh_over_locals`). Otherwise the call is a node over borrowed
containers, and that node is released alone too (`ov_csum_node_only_drop`).
The type system already refuses a read of the local after the call (it is
unique), and R1 refuses to store the rebuilt node anywhere that owns it.

**A node parameter handed to a rebuild.** Take `(let [e (bump d)] (weight
e))` or `(weight (bump d))` in a function of `d`. The rebuild's value is a
new node over `d`'s containers, so `d` is lent where that value is only read
(`ov_csum_holder`, and `ov_ok`'s call-argument rule). The value's node is
released alone (`ov_csum_pass_node`): every leaf of a pass-through
function's value is a constructor or a fresh call, so its node is the
call's own, whatever the arguments. The argument hoist also releases such a
value when it is handed to a lending parameter, and a node over borrowed
containers handed to a rebuild, `(bump (Drag v n))`.

**A rebuild inside a self-recursive loop.** In `(defn lop [d : D i : int] :
int (if (= i 0) (weight d) (lop (bump d) (- i 1))))`, `lop` now lends `d`,
and each turn's rebuilt node is released after the self call
(`elab_owned_self_node_args`).

Fixture `owned-csum-node-handed-to-rebuild`: 19432 B in 754 allocations
before, clean now. The interpreter and the flag-off build print the same
lines.

**A take leaf that builds a new node over the sub-node it hands out.**
`(match l (Cons x r) (Cons (vec-of 1) r) ..)` over a fresh list leaked the
whole list. Such a leaf is a constructor of the local's def over one sub-node
that the arm, or a nested `match`, binds, plus fresh containers. It is now a
part of the take (`ov_take_ctor_over_sub`). Its value is built first and the
keep walk frees the rest after it, so a plain field may read what the walk
frees (`(vec-of (vec-len x))`). The value is fresh, and the sub-node in it
is taken (`ov_ds_node`). Fixture `owned-dsum-take-rebuild-over-subnode`:
36656 B in 1383 allocations before, clean now. The interpreter prints the
same lines.

**Not open after all: a callee defined after its caller.** The facts are
inferred in dependency order (`fwd_gen_order`), and these shapes are clean
with the callee written last. What is open is a mutually recursive pair,
which leaks for a plain `Vec` parameter too. That is
[owned-param-wrapped-in-sum-other-path-leaks](owned-param-wrapped-in-sum-other-path-leaks.md)'s
cycle case.

Still open, flag on (each leaks; none is a memory error):

- **A nested rebuild over a node local or parameter**, `(bump (bump d))`:
  only a direct argument is followed to the handle.
- **A callee that keeps a node on one path** (pushes it onto a global Vec),
  or keeps a new node over the parameter's Vec. The parameter is not lent,
  so the release is emptied, and the nodes it does not keep leak.
- **A rebuild arm that drops a container it binds**, `(Drag v k) (Stop)`:
  the function is not a pass-through, and that Vec leaks.
- **A take leaf the hand-off refuses**:
  - a leaf that moves a container out and hands out a sub-node, `(do
    (vec-push! keep x) r)`;
  - a new node over a sub-node whose other fields are not fresh (a binder, a
    `let` local, a parameter);
  - a sub-node under two new nodes.
- **A tail that one store keeps and the value hands out.** The structure is
  shared, so leaking is the only safe answer without `rc`.

## Status (2026-12-16, a leaf that moves a field out)

Fixed, flag on, in `src/compiler/elab_ownsig_drops.c`:

**A take leaf whose statements name a field beside the sub-node.** A stack
pop, `(match l (Cons x r) (do (vec-push! keep x) r) ..)` over a fresh list,
leaked the whole list. The hand-off refused any leaf with statements that
name an arm binder. Now the statements are scanned
(`ov_take_stmt_binders`). A binder they name is moved out, or lent to a
callee that lends that parameter, which is still the walk's. The leaf is
the sub-node, a constructor over it, or a value that names no binder of the
arm. The drop after the leaf frees the fields the statements do not name,
then the node (`ov_dsum_rest_free_keep` with the part's `kmask`). A closure
that captures an arm binder, or inline C in the statements, refuses the
leaf, as does a leaf that names a field the statements name. A move under
`when` keeps the field from the free on both paths, so the path that does
not push leaks that one Vec, which is safe.

Fixture `owned-dsum-take-moves-binder-out`: 18552 B in 702 allocations
before, clean now. The interpreter prints the same lines. Its flag-off build hit an unrelated cc error,
[recursive-field-binder-pushed-into-vec-emits-bad-c](../archive/recursive-field-binder-pushed-into-vec-emits-bad-c.md)
(resolved 2026-12-25; the flag-off build now prints the same lines).

Still open, flag on (each leaks; none is a memory error):

- **A nested rebuild over a node local or parameter**, `(bump (bump d))`.
- **A callee that keeps a node on one path.**
- **A rebuild arm that drops a container it binds**, `(Drag v k) (Stop)`.
- **A move out under `when`**, `(do (when c (vec-push! keep x)) r)`: the
  field is kept from the free on both paths, so the path that does not push
  leaks it.
- **A take leaf the hand-off refuses**:
  - a move out under a nested `match`, `(match r (Cons y q) (do (vec-push!
    keep y) q))`;
  - a new node over a field the statements do not name, `(do (vec-push!
    keepl r) (Cons x (Nil)))`, and a new node over any other non-fresh
    field;
  - a sub-node under two new nodes.
- **A tail that one store keeps and the value hands out.** Leaking is the
  only safe answer without `rc`.

## Status (2026-12-16, a rebuild that drops, and rebuild chains)

Fixed, flag on, in `src/compiler/elab_ownsig_drops.c` and `stdlib/vec.tur`:

**A rebuild arm that drops a container it binds.** `tick`, `(Drag v k) (if
(> k 3) (Stop) (Drag v (+ k 1)))`, handed a fresh node leaked the Vec on the
path that dropped it. The argument hoist released the old node alone. Now a
pass-through parameter is *clean* when each container binder of its match
is named only as a direct argument of a leaf constructor, or nowhere on a
path (`owned_csum_pass_clean_mask`). Handed a fresh node, the hoist binds
the call's value and frees each container of the old node that the value
does not hold, then the node (`tur-owned-csum-pass-release`, a word compare
by the two defs' walk tables, so a value of another def works too). A
binder named anywhere else, such as pushed or read in a statement, keeps the
release node-only, the safe direction.

**A chain of rebuilds over a node local or parameter.** `(weight (bump (bump
d)))` leaked `d`'s node and its Vec. The walk of `d` now follows a chain of
pass-through calls through the argument hoist's `let`s (`ov_pass_chain_v`),
so `d` is lent through it. Its scope frees it whole, and the hoist releases
each inner value's node alone.

Fixture `owned-csum-rebuild-drops-binder`: 18424 B in 717 allocations
before, clean now. The interpreter and the flag-off build print the same
lines.

Still open, flag on (each leaks; none is a memory error):

- **A rebuild that drops a container, over a `let` local**, `(let [d (Drag
  (vec-of 1) n) e (tick d)] ..)`. The local's node is released alone at
  scope exit, where the value may already be gone, so no guard can read it.
- **A callee that keeps a node on one path.**
- **A move out under `when`**, and the take leaves the hand-off refuses (a
  nested move out, a new node over a field the statements do not name, a
  sub-node under two new nodes).
- **A tail that one store keeps and the value hands out.** Leaking is the
  only safe answer without `rc`.

## Status (2026-12-16, rebuilds over a `let` local)

Fixed, flag on, in `src/compiler/elab_ownsig_drops.c`:

**A rebuild that drops a container, over a `let` local.** In `(let [d (Drag
(vec-of 1) n) e (tick d)] (weight e))`, the local's node was released alone
at scope exit, so the Vec `tick` dropped leaked. The release now waits until
the loop over the scope's bindings is done. Where `e` is freed whole and
unconditionally at scope exit, or is the `let`'s value, `d`'s release is
appended after `e`'s drop (the drops run last-in first-out). It reads `e`
and frees each container of `d` that `e` does not hold
(`ov_csum_pass_guard_release`). Anywhere else, such as `e` moved, `^mut`,
handed on under an `if`, or a take from it, `d`'s node is released alone as
before.

**A chain of rebuilds bound by a later binding**, `e (bump (bump d))`. The
chain is followed to `d` under the argument hoist's `let`
(`ov_pass_chain_root`, in `ov_csum_pass_later` and
`ov_csum_fresh_over_locals`). So `d`'s node is released alone, and `e` is
fresh and freed whole.

Fixture `owned-csum-let-rebuild`: 10384 B in 396 allocations before, clean
now. The interpreter and the flag-off build print the same lines.

Still open, flag on (each leaks; none is a memory error):

- **A chain of dropping rebuilds over a `let` local**, `e (tick (tick d))`:
  the local's node is released alone, so a Vec an inner call drops leaks.
- **A `let` local handed to a rebuild on one path**, `e (if c (bump d)
  (Stop))`.
- **A callee that keeps a node on one path**, or keeps a new node over its
  parameter's Vec (`(let [e (Drag v (+ k 1))] (vec-push! kd e))`): the
  caller's old node is never released. A callee-side release needs the
  caller to hand the node over, the own analysis P5 has for deep sums.
- **A move out under `when`**, and the take leaves the hand-off refuses (a
  nested move out, a new node over a field the statements do not name, a
  sub-node under two new nodes).
- **A tail that one store keeps and the value hands out.** Leaking is the
  only safe answer without `rc`.

## Status (2026-12-17, a callee that keeps a node on one path)

Fixed, flag on, in `src/compiler/elab_ownsig_drops.c` unless noted:

**A parameter moved into an owner on one path.** `(defn g [d : D] (if (>
(weight d) 5) (do (vec-push! kd d) 1) 0))` is consumed (its callers hand it
over), but the path that did not push it freed nothing: the node and its Vec
leaked. A carrier sum or optional container parameter now gets the move
hand-off a Vec parameter has (`ov_param_handoff_body`,
`ov_csum_param_droppable`): the other paths free it. Not a sum with a
closure field: the base drop of a fresh by-value sum local releases those,
and a parameter has none.

**A `let` local moved on one path** was rejected outright: `(let [d (Drag
(vec-of 1 2) n)] (if (> n 3) (do (vec-push! kd d) 1) 0))` failed with
TUR-E0201 "cannot copy unique value". The drop the pass builds for the other
path names `d`, which the base language's unique-value check read as a second
use. That check (`src/compiler/elab_toplevel.c`) now skips such a drop, as
`binding_check_not_moved` already did (`elab_owned_drop_reads_maybe_moved`).

**A leaf whose statements move a container binder out of a carrier sum
node**: `(Drag v k) (if (> k 3) (do (vec-push! kv v) 1) 0)`. The take
hand-off's "the statements move a field out" path, which served deep sums
only, now serves a carrier sum node whose walk table holds containers and
plain values (`ov_take_csum_stmt_ok`, `OvTake.cstmt`). That leaf frees the
node's other containers and releases the node; the other leaves free all of
it. It covers a `let` local, and a consumed parameter of one (statement
takes only, `g_ov_take_param`: a binder handed back as the value is the
caller's to free).

**A leaf that keeps a new node over the binder**, `(let [e (Drag v (+ k 1))]
(do (vec-push! kd e) 1))`. The take leaf's `let` inits count as its
statements, when each binder they name was moved and the body names none of
the arm's binders. R1 gave a binder
in a constructor that built a local none of the checks a binder pushed
itself gets (`ov_sum_local_take_built`), so the parameter was never consumed.
Now a global's binder is refused there, and a parameter's is consumed. So
handing such a callee a global's value is TUR-E0719, where it used to put the
global's Vec in another owner on every call
(`errors/owned-global-part-rebuilt-by-callee`).

Fixture `owned-csum-param-kept-on-one-path`: 4912 B in 191 allocations
before, clean now, with `local-whole` left out. The baseline cannot compile
that function (the TUR-E0201 above). The interpreter prints the same lines,
with the flag on and off. The flag-off build failed in cc on pushing a
by-pointer parameter into a `Vec`
([recursive-field-binder-pushed-into-vec-emits-bad-c](../archive/recursive-field-binder-pushed-into-vec-emits-bad-c.md),
resolved 2026-12-25; it now prints the same lines).

Still open, flag on (each leaks; none is a memory error):

- ~~**A new node over the binder built inside the push**, `(vec-push! kd (Drag
  v (+ k 1)))`~~: fixed the same day, below.
- **A new node over the binder that is only lent**, `(let [e (Drag v ..)]
  (weight e))`: the binder is not moved, so the leaf is no take, and both
  nodes and the Vec leak, as before.
- **A binder handed back as the value**, `(Two a b) (do (vec-push! kv a)
  b)` on a parameter: the hand-off is a local's only.
- **A move under a tail self call**, `(g d (- i 1))`, as for a Vec
  parameter.
- A chain of dropping rebuilds over a `let` local; a local handed to a
  rebuild on one path; a move out under `when` and the take leaves the
  hand-off refuses; a tail that one store keeps and the value hands out (as
  before).

Found on the way, a memory error and not this report's:
[owned-sum-place-binder-moved](../archive/owned-sum-place-binder-moved.md). A
binder of a `^mut` carrier sum global moved into an owner was a use after
free. It was fixed the same day (TUR-E0719 now), along with the next two
items.

## Status (2026-12-17, later): a new node in the push, a `match` that is a statement

**A new node over the binder built inside the push**, `(vec-push! kd (Drag v
(+ k 1)))`. R1's constructor-value check (`ov_csum_local_why`) never asked
about a binder, so the parameter it views was not consumed: its caller kept
the argument and the callee could not free it. The check now gives a binder
the same answer as a binder moved itself: a global's or a borrowed view's is
refused (the use-after-free half,
[owned-sum-place-binder-moved](../archive/owned-sum-place-binder-moved.md)), and a
parameter's consumes the parameter (`ov_binder_move_consumes`, called where
the value moves the binder: `ov_csum_move`, `ov_sv_move`). The callee then
frees the argument on its other paths, as for a binder pushed itself.

**A parameter whose one `match` is not the body's value.** The take
hand-off read a parameter's `match` in value position only, so a consumed
parameter leaked the node, and the containers it did not give up, when the
`match` sat under the body's `let`, `(let [kk (vec-new)] (match d ..))`, or
was a statement of it, `(match d (Drag v k) (vec-push! kk v) (Stop) nil)
(vec-len kk)`. That was so for a binder moved itself, before this change too.
`ov_take_leaves` now walks into the body's `let` when no init names the
parameter (`ov_take_stmt_scope`). It also takes a `match` on the parameter as
a statement of a `do` when nothing after it names the parameter
(`ov_take_stmt_match`, `OvTake.stmt`). There each leaf is a statement:
what it names of the arm's binders, moved or kept, is spared, and the rest
of the node is freed with it (`ov_take_stmt_part`). A leaf naming none of
them frees all of it. This applies to a parameter of a carrier sum node
only. A local's scope already frees one there, and a deep sum parameter
takes another path.

Fixture `owned-csum-param-node-over-binder` (leak-checked): five callees,
each keeping a new node over the binder, the binder itself or one of two
containers, with the `match` as the value, as a statement, or under the
body's `let`. 4696 B in 183 allocations before, clean now. The interpreter
prints the same lines, with the flag on and off.

Still open, flag on (each leaks; none is a memory error):

- **A parameter's `match` that something after it reads**, `(match d ..)
  (weight d)`, or that an init of the body's `let` reads, `(let [w (weight
  d)] (match d ..))`. Each keeps the leak it had: the hand-off steps back
  rather than free the node before that read. (The `let` init that only
  lends it is fixed the same day, below.)
- The items listed under the previous status, but the first. (The lent new
  node, the one-path rebuild, the `let` chain of rebuilds and the move
  under `when` are fixed the same day, below.)

## Status (2026-12-17, last): moves under `when`, lent nodes, one-path and chained rebuilds

Six more shapes are freed with the flag on. Each one used to leak; none was
a memory error.

**A move under `when`**, `(do (when (keep? x) (vec-push! keep x)) r)`. A
take leaf whose statement `if` moves a binder on one branch spared that
field on both paths, so the path that skipped the move leaked it. The
hand-off now looks for each statement `if` with one branch that moves
fields of the arm's binders that nothing else names: not the other branch,
not the test, not the leaf's other statements. A lent read, such as the
test `(> (vec-len v) 7)`, does not count. The other branch then frees those
fields (`ov_take_when_els`, `OvTake.els`): an `else` for a `when`, a `then`
for an `unless`. Nested `if`s are walked the same way. This covers a `let`
local of a deep sum and of a carrier sum node, a consumed parameter whose
`match` is a statement, and two `when`s over two fields. A read of the
field after the `when` is still TUR-E0005, so the free never comes before
a read.

**A new node over a local's binder that is only lent**, `(let [e (Drag v
(+ k 1))] (weight e))`. Before, the local, both nodes and the Vec leaked. A
node built over a binder of a `let` local's `match` now counts as only
holding that binder, as one over a parameter's binder already did
(`ov_csum_holder`). The new node is released node-only, and the local is
freed whole after it. This also holds when the arm hands the rest of a
deep sum out.

**A consumed parameter that an init of the body's `let` reads before its
`match`**, `(let [w (weight d) kk ..] (match d ..) ..)`. The read stopped
the statement take. A read that only lends the parameter to a call
returning a scalar has finished before the arm runs, so it no longer
counts (`ov_only_lent_read`).

**A local handed to a rebuild on one path**, `e (if c (bump d) (Stop))`.
Before, `d` was released node-only and `e` got no drop at all, so `d`'s Vec
leaked on the other path. `e` now counts as fresh when each other branch
builds its node fresh (`ov_csum_fresh_over_locals`). The scope's release
then frees what of `d` the value does not hold, which on the other path is
all of it (`ov_pass_if_branch`). This works for either branch, through
nested `if`s, and for a chain of rebuilds, `(bump (bump d))`. For a chain,
each inner call must be clean on the argument `d` comes through
(`ov_pass_chain_clean`). A test on the way may lend `d` to a call returning
a scalar, `(if (> (weight d) 5) (bump d) (Stop))`: it runs before the
branch.

**A chain of rebuilds through a `let`'s bindings**, `d (Drag ..) e (tick d)
z (tick e)`, where `tick` may leave the Vec to its caller. Only the last
binding was freed whole, so a Vec left on the way leaked. Each binding
handed to the next is now released at scope exit by the guarded release,
last binding first. So `d`'s release reads `e` before `e`'s own release
runs. A local that is itself a rebuild of an earlier one qualifies
(`ov_csum_pass_guard_later_ok`).

Found on the way, in the compiler itself: `ov_tent_take` never set an
`OvTent`'s `strict` flag, and most tentative-lend sets are not zeroed. So
`elab_owned_resolve_tentative_lends` read an uninitialized `bool`, which
UBSan reported for two fixtures once this change reached the path more
often (`owned-param-moved-on-one-path`, `owned-return-in-later-init`). The
flag now starts false.

Fixtures (leak-checked; "before" is the flag-on build without this change):

| Fixture | Before |
| --- | --- |
| `owned-take-move-under-when` | 14984 B in 574 allocations |
| `owned-csum-node-over-local-binder` | 12584 B in 476 allocations |
| `owned-take-param-let-read` | 1320 B in 53 allocations |
| `owned-csum-pass-on-one-path` | 15096 B in 581 allocations |
| `owned-csum-pass-let-chain` | 9680 B in 374 allocations |

All five are clean now. The interpreter prints the same lines, with the
flag on and off.

Still open, flag on (each leaks; none is a memory error):

- ~~**A parameter's `match` that something after it reads**, `(match d ..)
  (weight d)`~~: fixed the same day, below, for reads that lend it to a
  call returning a number.
- **A binder handed back as the value**, `(Two a b) (do (vec-push! kv a)
  b)` on a parameter: the hand-off is a local's only.
- **A move under a tail self call**, `(g d (- i 1))`, as for a Vec
  parameter.
- **A move out under a nested `match` on a sub-node**, `(Cons x r) (match r
  (Cons y q) (do (vec-push! keep y) (total q)) ..)`. This is the take leaf
  the hand-off still refuses, along with a new node over a non-fresh field.
- **A new node over a binder that is the arm's value**, `(let [e (Drag v
  ..)] e)`, and one of the local's own deep sum type, `(let [e (Cons x
  (Nil))] (total e))`.
- **A later binding that rebuilds the local on both branches**, `e (if c
  (bump d) (tick d))`.
- **A chain whose last binding is taken apart by a `match`** rather than
  freed whole. The binding before it is then released node-only, as
  before.
- A tail that one store keeps and the value hands out (as before).

## Status (2026-12-17, a read after the `match`)

**A consumed parameter's statement `match` that something after it reads**,
`(match d (Drag v k) (vec-push! kk v) (Stop) nil) (+ (vec-len kk) (weight
d))`. The node leaked: a drop in the arm would have freed it before the
read, so the hand-off stepped back. The statement take now accepts later
items that only lend the parameter to a call returning a number or a flag
(`ov_take_stmt_match`). The drops then do not go in the leaves. One drop
goes after the `do`'s value instead (`OvTake.end_do`): a `match` on the
parameter that frees each constructor's fields its arm did not name
(`ov_dsum_rest_free_keeps`), then releases the node. Each arm must be one
leaf, with no guard, so that what it names is the arm's on every path. An
arm that moves a field on one path only keeps its leak.

That check, `ov_only_lent_read`, no longer counts a call returning a `cstr`.
One may point into a container of the parameter, which the arm (or, before
this change, the `let` init's take) then frees.

Fixture `owned-take-param-read-after` (leak-checked): the read in the value,
in a statement before it, a push into a global, and an arm that keeps one
field of two. 3112 B in 123 allocations before, clean now. The interpreter
prints the same lines, with the flag on and off.

Still open, flag on (each leaks; none is a memory error):

- **A later read that is not a lend to a call returning a number**, such
  as a second `match` on the parameter, and an arm that moves a field on
  one path only, when something reads the parameter after the `match`.
  (Fixed in the next status.)
- **A binder handed back as the value**, `(Two a b) (do (vec-push! kv a)
  b)` on a parameter: the hand-off is a local's only.
- **A move under a tail self call**, `(g d (- i 1))`, as for a Vec
  parameter.
- **A move out under a nested `match` on a sub-node**, `(Cons x r) (match r
  (Cons y q) (do (vec-push! keep y) (total q)) ..)`. This is the take leaf
  the hand-off still refuses, along with a new node over a non-fresh field.
- **A new node over a binder that is the arm's value**, `(let [e (Drag v
  ..)] e)`, and one of the local's own deep sum type, `(let [e (Cons x
  (Nil))] (total e))`.
- **A later binding that rebuilds the local on both branches**, `e (if c
  (bump d) (tick d))`.
- **A chain whose last binding is taken apart by a `match`** rather than
  freed whole. The binding before it is then released node-only, as
  before.
- A tail that one store keeps and the value hands out (as before).

## Status (2026-12-17, a later `match`, and a leaf on each path)

**A later read that is a second `match` on the parameter**, `(+ (vec-len
kk) (match e (Two a b) (+ (vec-len a) (vec-len b)) (No) 0))`. The check
on the items after the statement `match` (`ov_only_lent_read`) now walks
them instead of asking whether the whole item is a number. A `match` whose
scrutinee is the parameter counts as a lend when each arm reads its
container binders the same way: lent to a call returning a number, or
matched again, at most four deep. A `defer` that names the parameter is
refused outright, since it runs after the drop.

**An arm whose leaves name different fields on different paths**: an `if`
with a leaf on each branch, a move under `when`, two `when`s, one nested
in another. The drop after the `do`'s value cannot read that from the arm.
So the hand-off now binds a `^mut` mask around the `do`'s items
(`__ov_tk_N`, `-1` to start). Each leaf first sets the mask to the fields it
spared, and each `when`'s other branch clears the bit of the field it did
not move. The drop frees each field whose bit is clear
(`ov_dsum_rest_free_flag`), then releases the node. An arm with one leaf
on every path keeps the static per-constructor drop, with no mask.

Fixture `owned-take-param-read-after-paths` (leak-checked): a second
`match` reading the arm's binders, an `if` with a leaf on each branch, a
move under `when`, two `when`s and a nested `when`. 6816 B in 259
allocations before, clean now. The interpreter prints the same lines, with
the flag on and off.

Found on the way, flag-independent and fixed here: a `defer` that captured
a pass-by-pointer parameter (a by-value sum or a wide struct) copied the
pointer into the defer's value slot, so the defer read garbage. See
[defer-captures-pass-by-pointer-param](../archive/defer-captures-pass-by-pointer-param.md).

Found on the way, flag on and older than this work: a sum read after one
of its binders was moved into a container that has since been dropped is a
use-after-free. See
[owned-binder-moved-out-then-sum-read](../archive/owned-binder-moved-out-then-sum-read.md),
fixed the same day: such a read is TUR-E0720 now, unless the container
still holds the part.

Still open, flag on (each leaks; none is a memory error):

- **A later read that does more than lend**: one in a lambda, a `defer`,
  or a call returning a container or a `cstr`. The hand-off steps back.
- **A binder handed back as the value**, `(Two a b) (do (vec-push! kv a)
  b)` on a parameter: the hand-off is a local's only.
- **A move under a tail self call**, `(g d (- i 1))`, as for a Vec
  parameter.
- **A move out under a nested `match` on a sub-node**, `(Cons x r) (match r
  (Cons y q) (do (vec-push! keep y) (total q)) ..)`. This is the take leaf
  the hand-off still refuses, along with a new node over a non-fresh field.
- **A new node over a binder that is the arm's value**, `(let [e (Drag v
  ..)] e)`, and one of the local's own deep sum type, `(let [e (Cons x
  (Nil))] (total e))`.
- **A later binding that rebuilds the local on both branches**, `e (if c
  (bump d) (tick d))`.
- **A chain whose last binding is taken apart by a `match`** rather than
  freed whole. The binding before it is then released node-only, as
  before.
- A tail that one store keeps and the value hands out (as before).
