# A sum with a container in an arm leaks every let-bound node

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
elsewhere (`ov_csum_fresh_over_locals`, `src/compiler/elab_owned.c`), as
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
`src/compiler/elab_owned.c`). This covers `sum-with-container-arm-byvalue`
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
  freed. A list a lambda captures, or one handed to a function that keeps
  it, is left alone as well.
- **The shared Vec itself.** In `(g v n)`, where `g` builds a node over its
  parameter `v`, the caller does not free `v`, because `g` may keep it.

