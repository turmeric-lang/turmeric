# owned-sig: a drop built from a type's structure -- investigation

> Status: investigation (2026-12-18); slice 2 has since been built, see "What
> was built" at the end. It is item 2 of "What is next" in
> [owned-signatures-spike-plan](owned-signatures-spike-plan.md), looked at
> before deciding whether to build it.

How this was done: read-only, on the tree at `afd0196d`. Probes were
`./build/tur --enable=owned-sig check` with `TUR_OSIG_TRACE=1` on the 31
fixtures `tools/spike/owned-score.sh --enable=owned-sig` lists as LEAK (169
CLEAN / 31 LEAK / 104 REFUSED / 0 UNSOUND of 304), on 9 REFUSED fixtures, and
on one probe file (appendix), which was also built once with ASan. The line
counts in section 1 come from a regex call graph over `elab_ownsig_drops.c`, not
from the compiler: read them as within ten percent.

The findings were written by a second pass of the same session and have not
been re-derived line by line; the file and line references are there so that
anyone building on this can check the one they depend on.

All paths below are relative to `src/compiler/` unless they start with
`stdlib/`, `tests/` or `docs/`.

## 1. What the spike borrows from elab_ownsig_drops.c

The export block is elab_ownsig_drops.c:33407-33811 (declared elab_internal.h:2646-2664).
Call sites are in elab_ownsig.c.

| export (elab_ownsig_drops.c line) | what it does | kind | used at (elab_ownsig.c) |
|---|---|---|---|
| `osig_type_owns` (33473) | drop class != 0, or a stdlib container | classify | 336 (`tracked`) |
| `osig_type_droppable` (33515) | a free can be built for the type | classify | 565, 2154, 2779, 2889 |
| `osig_type_unboxed_sum` (33493) / `osig_type_boxed_sum` (33505) | which of the two sum layouts | classify | 1433, 2493 / 2494 |
| `osig_struct_owned_fields` (33523) | bit mask (31 fields max) of a by-value struct's owning fields | classify | 506, 571, 1140, 2068, 2850, 2865, 2886 |
| `osig_field_inline_part` (33539) | field is a nested by-value struct held inline | classify | 1142 |
| `osig_type_boxes_payload` (33568) | sum whose payload is a plain struct in a box (`ov_glued_sum`) | classify | 2719, 2784, 2888, 2944 |
| `osig_type_reaches_container` (33582) | a container is reachable through the type | classify | 2720, 2944 |
| `osig_build_drop` (33663) / `osig_build_drop_fields` (33666) / `osig_build_drop_replaced` (33752) | build the free as a Form and elaborate it | build | 577-579 (`mk_drop`) |
| `osig_build_node_release` (33647) | `(tur-owned-node-release v)` for a sum shell | build | 553 |
| `osig_env_take` (33600) | make a lambda's env own a captured container (mask + descriptor) | build | 1067 |
| `osig_patch_elem_op` (33764) | rewrite the `owned` word of vec/mutmap element ops from the type | build | 2095 |
| `osig_closure_drop_setup` (33633) | declare `tur_closure_drop` | build | 3427 |
| `osig_retarget` (33808) | repoint a built free at the real binding | build | 555, 581 |
| `osig_drop_defer` (33806) | `EX_DEFER` wrapper | build | not called by the spike |

The classification is three small integer codes:

- `osig_drop_class` (33454): 0 nothing; 1 container; 2 a sum with its own
  free (deep sum / optional container / carrier sum); 3 by-value struct,
  field by field; 4 container of closures.
- `osig_field_kind` (33420): 1 optional container, 2 sum of containers,
  3 container, 4 nested struct or sum with its own free, 5 function value.

Transitive size (regex call graph over elab_ownsig_drops.c, `cg.py`; function
pointers and macros are not followed, so treat as +-10%):

- union of everything the exports reach: **124 functions, about 1,980 lines**
  of the file's 33,811 (1,009 functions, 28,456 lines in function bodies).
- the classifiers alone: 100 functions, about 1,610 lines.
- the builders add 19 functions, about 330 lines, on top of the classifiers.
- none of the existing implementation's escape or freshness analyses are
  reached (`ov_sum_fresh`, `ov_dsum_fresh`, `ov_csum_value_why`, the handle
  walk: all absent from the closure).

So the "borrowed glue" is about 6% of elab_ownsig_drops.c, and four fifths of that
is one question asked many ways: *what does a value of this type own?*
The largest pieces: `ov_csum_free_named` (25660, 165 lines),
`ov_container_desc` (9246, 69), `ov_drop_eligible` (9629, 54),
`ov_csum_def` (24037), `ov_dsum_code` (25968), `ov_vcsum_elem` (24092),
`ov_fsum_elem` (532), `ov_cstruct_elem_d` (9513), `ov_sum_classes` (455).

Outside elab_ownsig_drops.c the built Forms depend on:

- stdlib leaves with an `owned` flag word: `vec-free-o` (stdlib/vec.tur:404;
  bit 0 element boxes, bit 1 rc, bit 2 closures, bit 4 + descriptor from bit
  24), `mutmap-free-o` (stdlib/mutmap.tur:741), `map-free` (stdlib/map.tur:746),
  `set-free` (stdlib/set.tur:461);
- the descriptor interpreter `tur-owned-drop-word` (stdlib/vec.tur:883): one
  byte per nesting level, five levels at most (elab_ownsig_drops.c:9246, `depth >= 5`);
- the emitter's per-program glue: `__tur_owned_glue(id, w)` and
  `__tur_owned_sum_glue(id, w, walk)` (emit_expr.c:9792-10056, about 265
  lines), written from a registry of types (`g_ov_glue_types[1024]`,
  elab_ownsig_drops.c:584-594) just before `tur-owned-drop-word` (emit_fns.c:6266-6278);
- the deep-sum table walk `tur-owned-sum-walk` (stdlib/vec.tur:986) with
  `emit_owned_dsum_type_table` (emit_module.c:100);
- backend folds of named probes, resolved per specialization with
  `emit_resolve_type`: `tur-owned-sum-table` / `tur-owned-sum-word`
  (emit_expr.c:14473-14510), `tur-owned-box-word` (14549),
  `tur-vec-elem-wide?` (14681), `tur-wide-byval?` (14347).

**There are already four separate "free by type" mechanisms** for owned
values, each with its own list of accepted shapes: Forms per shape
(elab_ownsig_drops.c), the descriptor word (stdlib), the registry switch (emitter),
and the deep-sum table (emitter + stdlib). A type gets a free only where one
of the four lists names its shape.

---

## 2. Drop machinery outside elab_ownsig_drops.c (works with the flag off)

### Per-type C functions the base compiler already emits

- `drop_glue_tur_adt_<T>(void *)`: frees the owning fields of the live
  constructor, then the node. emit_module.c:12402-12460; fields in
  `emit_adt_glue_field_drops` (12349-12400): rc, weak, ref, a boxed nested
  aggregate (`drop_inner_def`, recursive call), `any` (`__tur_any_drop`), a
  boxed function field (`TUR_CLOSURE_DROP`). **Recursion is plain C
  recursion through `drop_inner_def == def`** (elab_structs.c:1462-1490).
- `drop_fnfields_<T>`: the lambda fields of a stack-resident struct local
  (emit_module.c:12462-12497).
- `drop_localowned_<T>`: the spine of a stack-resident recursive local
  without freeing the local itself (emit_module.c:12499-12530).
- closure environments: `drop_glue_<env>` (emit_expr.c:182-309, owned
  captures at 309) reached through the header before the fat pointer;
  `tur_closure_drop` (emit_module.c:13361) is a **type-erased, self-describing
  drop**: any closure word can be dropped without knowing its type.

`AdtDef.needs_drop_glue` (types.h:315) is set in elab_structs.c for: a boxed
function field (1386-1397), rc/ref/weak (1406-1408, 1695-1697), a nested
by-value product that itself needs glue (1419-1426, 1681-1685), direct
self-reference when not `^copy` and not `^heap` (1483-1490), `any` when not
`^copy`/`^heap` (1718-1720). It does **not** cover containers, parametric
monomorphs (1415: "threading that through is separate work"), `^heap` nodes
or `^copy` types (by design: `^copy` lets two values share a tail, 1471-1481).

### Scope-exit frees the emitter decides on its own

Each is an emit-time escape walk over the `let` body, independent of the
spike (emit_expr.c):

| decider | line | frees |
|---|---|---|
| `let_binding_env_freeable` | 3159 | a let-bound lambda's env (takes `osig_fn_fate`: 3164, 3188, 3290) |
| `let_binding_mut_cell_freeable` | 3717 | a `^mut` cell |
| `let_binding_box_freeable` / `_union_` / `_sum_box_` | 3824 / 3890 / 4782 | boxes of boxed values |
| `let_binding_any_freeable` | 3956 | an `any` payload box |
| `let_binding_sum_closure_freeable` | 5985 | the closure in a by-value Option/Result local |
| `let_binding_struct_scp_handout` | 6552 | same, through a struct field |
| `let_binding_vsp_box_freeable` | 6670 | the payload box of `(Result Struct E)` etc. |
| `let_binding_vsp_mut_set_mode` / `_freeable` / `_glue` | 6750 / 6773 / 6809 | same, across `set!` |
| `let_binding_fnfld_freeable` / `_part_` | 6846 / 6855 | struct lambda fields (`Binding.drops_fn_fields`, `fnfield_part_mask`) |
| match-owned scrutinee payload | 10058 on | a fresh producer's payload box at a `match` |

They are collected in `emit_let_value` (7130-7500) and have twins in the CPS
emitter (emit_cps_ir.c:204-243, 9527-9616, 11087, 12301-12324).

How the spike coordinates today: for let-bound lambdas it hands the emitter
an answer (`Binding.osig_fn_fate`, expr.h:1271); for struct lambda fields it
clears the elaborator's flags (`taken_add`, elab_ownsig.c:2116-2136, 2154-2156).
The other deciders are not told anything (plan, "The base compiler's own
frees ... were not audited").

### Representation facts a structural drop needs, and where each lives

| fact | source |
|---|---|
| form of a type in a position (scalar bits / heap ptr / by-value aggregate / boxed aggregate / int64 carrier / fat handle / thin fn) | `repr_of(type, position)`, types.c:6463; enums types.h:2092-2109 |
| a container slot holds a box or the word itself | `container_elem_form`, types.h:2110-2120; `type_is_boxed_container_elem`, types.c:4584 |
| niche `(Option P)`: the word is the payload pointer or 0 | `adt_app_is_niche_option`, types.h:2066 |
| `^heap` node (typed pointer) | `type_is_heap_adt`, types.c:6345 (`type_is_heap_struct` is always false now, 6332) |
| flat by-value product vs tagged sum | `adt_is_byvalue_product`, types.c:4307; `adt_glue_is_tagged`, emit_module.c:12343 |
| a field is held inline vs behind a carrier word | `adt_field_is_inline_byval`, types.c:4386; `CtorField.drop_inner_def` / `erased_adt`, types.h:224-232 |
| the C member path of a field | `adt_field_member_path`, emit_core.c:6843 |
| a function field is a fat handle | `full_type->as.fn.boxed`, elab_structs.c:1386-1392 |
| a node may be region memory, so frees must not call `free` directly | `region_free_fn()` (emit_module.c:12456), `TUR_REGION_FREE` (stdlib/vec.tur:1022, 1027) |
| type under the current specialization | `emit_resolve_type(ctx, t)` (used by every fold above) |
| Map/Set entries are reference-counted by the HAMT, which frees a value by a descriptor it is handed | `elab_owned_value_desc`, elab_ownsig_drops.c:9319-9326 |

Everything a structural drop needs to know about layout is already recorded;
`repr_of` was built to be the single answer. What is missing is one consumer
that recurses.

---

## 3. Shapes that are tracked and not freed, or not tracked at all

Probe `a.tur` (appendix), `TUR_OSIG_TRACE=1 ./build/tur --enable=owned-sig check`:

| shape | trace | result |
|---|---|---|
| `(defdata ^heap Shape (Dot (Vec int)) (Two (Vec int) (Vec int)))` local | `unfreed given '__v' (Vec int)` | untracked: the vector is given to nobody; leaks |
| `(defdata ^heap Op (Run (fn [int] int)) (Nop))` local | `unfreed no-glue 'o' (type Op)` | tracked (`holds_closure`), never freed |
| `(defstruct ^heap HS [f : (fn [int] int) n : int])` local | `unfreed no-glue 'h' (type HS)` | tracked, never freed |
| `(Some (fn ...))` local | `unfreed no-glue 'o' (type (Option (fn [int] : int)))` | tracked, never freed by the pass |
| `(Result (Vec int) IoErr)` with `(defopaque IoErr :int)` | `unfreed given '__v' (Vec int)` | untracked; leaks |
| `(Vec Pt)` with `Pt [xs : (Vec int) n : int]` | none | freed (a struct of containers is a registered glue type) |

ASan on that probe: leaks from the first, second, third and fifth rows
(`heap_hysum_hylambda`, `heap_hystruct_hylambda`, a `vec_new` and two
`vec_push` buffers in the stacks).

Why these have no free, in the code:

- every sum and struct classifier excludes `^heap` defs:
  `ov_byval_struct` (elab_ownsig_drops.c:147-155), `ov_dsum_walkable` (26006-26010),
  `ov_fsum_elem` (543), `ov_owns_nothing` (669: "A `:heap` node is shared
  memory").
- a sum of closures (`ov_fsum_elem`, 532) and a sum of containers
  (`ov_vcsum_elem`, 24092) are glue types **as container elements**
  (`ov_glue_type`, 634) but are not in `osig_drop_class` (33454-33470) as
  locals: the existing implementation left such locals to the base emitter's
  `let_binding_sum_closure_freeable`.
- the deep-sum walk refuses a closure, a struct that owns, a by-value sum,
  and a def that holds the walked def back (`OV_DS_BAD`, 25962-25999), and
  generic nodes go through a second copy (`ov_dsum_gen_code`, 26167).
- the descriptor word stops at five levels and returns 0 for any element it
  cannot name (9246-9307); a 0 anywhere makes the whole container undroppable.

What the 31 LEAK fixtures say (the trace of each LEAK fixture; rows are distinct
name/type pairs, 8 shown per fixture at most):

- `no-glue`: 18 rows in 9 fixtures. Types: `Box` = `(B (fn [int] int)) (E)`,
  `(Option (fn [int] int))`, `(Result (fn [int] int) int)`,
  `(Result Pos (fn [int] int))`, `(Option Handler)` (struct with a lambda),
  `Act` = `(Run (fn [int] int) Pos) (Stop)`, `Panel`, `(Hook int)`, `H`.
  All are sums or structs that hold a lambda. Most are the value a `set!` of
  a global replaces: elab_ownsig.c:2779-2781 warns `KEPT_NO_FREE` ("no free
  is built yet for a value of its type") and `mk_drop` (565-568) gives up.
- `given` (12 rows, 9 fixtures): a container handed to a value of an
  untracked type. In the global fixtures the types are compositions the
  classifiers do not name: `(defdata Mode (Running Game) (Menu int))`,
  `(Option Game)`, `(Result Game cstr)` with `Game [items : (Vec int) at : Pos
  score : int]` (tests/fixtures/owned-global-cstruct-sums/input.tur:20-30);
  `(Hold (Vec int))` of a generic `Hold [A]`; `Counted [items : (Vec int)
  count : rc<int>]` (owned-global-container-set-leaks:12).
- `lambda-left-to-base` (18 rows, 10 fixtures): let-bound lambdas the base
  compiler is trusted to free. Not a type-shape gap.
- 8 fixtures print no reason at all (`owned-ret-drops`, `owned-vec-push-moves`,
  six `owned-global-*`): the leak is not on a path that calls `mk_drop`.

The six named silent local leaks:

| fixture | leak | cause seen | would a structural drop fix it? |
|---|---|---|---|
| owned-unwrap-or-non-container | 112 B / 4 | `no-glue` on `(Option (fn [int] int))` local and temporary; `given 'd' ptr<void>` inside the generic `unwrap-or` | the two Option locals yes; the generic body only if a drop resolves under specialization |
| owned-node-sum-closure-elem | 96 B / 4 | `M = (Both (Vec int) (fn [int] int)) (No)` as an element; lambdas left to base | partly: the element drop exists (`ov_dsum_clo_elem`), the leak is in who owns the lambda at a push |
| owned-ret-drops | 16 B / 1 | box of `(Result Index int)` after a `match` took the struct out; no trace row | not by itself: needs "drop the rest after a partial move" plus taking the box away from `let_binding_vsp_box_freeable` |
| owned-vec-push-moves | 8 B / 1 | a lambda's env; no trace row | no (lambda ownership, item 4) |
| owned-lambda-param-view-fresh | 824 B / 12 | containers given to lambdas; lambdas left to base | no (captures) |
| owned-container-in-mut-cell-dropped | 2728 B / 58 | containers given to `^mut` cells captured by lambdas | no (cells and captures) |

REFUSED: I sampled 9 of the 15 fixtures refused with "a value nobody here
owns is stored where an owner is needed". None of the nine is refused
because a type is untracked; they are partial moves out of a struct or sum
(`(.o w)`, `(match (.r h) (Ok v) v ...)`, `(ok-val r)`), branch joins, and
function values. A structural drop is a precondition for accepting partial
moves (the rest must be freeable with the moved part left out) but does not
by itself turn any sampled refusal into an acceptance.

---

## 4. Design sketch: one generator keyed on type structure

### Shape

One question in the elaborator, one fold in the emitter, one C function per
ground type.

```c
/* elab side: replaces osig_drop_class / osig_field_kind / osig_type_owns /
 * osig_type_droppable / osig_type_boxes_payload / osig_type_reaches_container
 * and the ov_* shape lists behind them. */
typedef enum { OWN_NOTHING, OWN_OWNS, OWN_OPEN /* mentions a type variable */,
               OWN_SHARED /* ^copy, rc/ref, opaque: not ours to free */ } Owns;
Owns type_owns(const Type *t);          /* memoised per type, cycle-safe */

/* The free of local `v`, leaving out the parts in `moved`. One Form for
 * every type:  (tur-drop (& v) MASK)  */
Expr *osig_build_drop(Elab *e, Binding *v, uint32_t moved_fields, Span sp);
```

```c
/* emit side */
int  drop_id(EmitCtx *ctx, Type ground);    /* registry lookup by type_eq; 0 = owns nothing */
void emit_drop_functions(EmitCtx *ctx, Buf *file);   /* forward decls, then bodies */
/* fold: (tur-drop (& x) mask)  ->  __tur_drop_<id>((void *)&x)   with
 *       id = drop_id(emit_resolve_type(ctx, type of x))                    */
```

This is the existing registry (`ov_glue_id`, elab_ownsig_drops.c:584-594, and the
count-re-read loop at emit_expr.c:10006-10010) with the per-shape `if` chain
replaced by a recursion, and the existing fold mechanism (emit_expr.c:14473)
for resolution under specialization. Emitter-side functions rather than
Forms, because:

- recursion needs a named thing to call; Forms would need a generated `defn`
  per type, elaborated in the middle of another function's elaboration;
- a generic body's type is only known per specialization, which is an
  emitter fact (`emit_resolve_type`); the existing Form builders cannot free
  anything typed by a type variable except through folds for the same reason;
- the base compiler's own glue is already emitter-side C per type
  (`drop_glue_tur_adt_<T>`), so the two can be merged later.

### Cases of `__tur_drop_<id>(void *p)` (p points at the slot)

Decided by `repr_of(t, position)` and the def:

1. scalar, cstr, raw pointer, C function pointer, borrow, opaque handle,
   `^copy` def, rc/ref/weak: `drop_id` = 0, no call. (rc stays with the base
   compiler's defers; plan limit "rc<T>, ref<T> are left to the existing rules".)
2. function value (fat handle): `if (w) TUR_CLOSURE_DROP(w)`. The env's own
   glue frees what it owns.
3. `any`: `__tur_any_drop`.
4. niche `(Option P)`: `if (w) __tur_drop_<P>(p)`.
5. by-value product: each owning field in reverse; an inline field recurses
   on `&s->f`; a field behind a carrier word recurses on the box, then
   `TUR_REGION_FREE(box)`.
6. by-value sum: `switch (s->tag)`, then as 5 for the live constructor.
7. node on the int64 carrier or a `^heap` typed pointer: load the pointer;
   `switch (node->tag)`; fields as 5; `TUR_REGION_FREE(node)`. A
   self-typed last field is a loop, not a call, so a long list does not
   overflow the stack (the existing walk does this: stdlib/vec.tur:986-1016).
8. Vec / MutableMap: for each live slot `__tur_drop_<elem>` on the slot or
   its box (`container_elem_form`), then the buffer and header. First slice:
   call the existing leaf with its descriptor when `ov_container_desc` is
   nonzero, and add one descriptor kind, "drop each element with glue id N",
   for everything else. Map / Set: keep the HAMT's counted path and hand it
   the same new kind.
9. still a type variable after resolution (a body that is not specialised):
   no call; counted as unfreed. Sound, leaks.

### Termination on recursive types

`drop_id` registers the type and returns its id before the body is written;
a field of the same type finds the id already there. Bodies are emitted from
a loop that re-reads the count, after forward declarations for all ids. This
is how `drop_glue_tur_adt_<T>` already recurses (emit_module.c:12425-12438
emits the forward declarations) and how the registry already grows while it
is being written (emit_expr.c:10006). `type_owns` needs the same guard on
the elaborator side: a visiting set, answering "assume it owns nothing new"
for a type met again (as `ov_dsum_elem` does, elab_ownsig_drops.c:26052-26062).

### Not freeing twice

Three sources of a second free, each needs a rule:

1. **The emitter's scope-exit deciders** (table in section 2). Rule: one
   Binding bit, set by the pass on every binding whose fate it decided
   (dropped here, moved, or deliberately kept); every decider returns false
   for a binding with the bit set. `osig_fn_fate` is this rule for one
   decider; generalise it. Both emitters (direct and CPS) must check it.
2. **The base compiler's glue for `needs_drop_glue` types** (move-only
   structs with rc/any/self fields): the structural drop must call
   `drop_glue_tur_adt_<T>` / `drop_localowned_<T>` for the fields those
   functions already cover and add only what they miss (containers), or the
   two must be merged into one body. Not doing so frees a self-recursive
   spine twice.
3. **Frees of temporaries that have no binding** (a fresh producer's payload
   box at a `match`, emit_expr.c:10058 on; `g_vsp_free_reap_once`). The pass
   names temporaries with hidden locals (`__osig_tN`), which turns some of
   these into case 1, but I did not establish that it covers all of them.

The uniqueness the drop relies on comes from the pass, not the type: a type
is freed structurally only if `tracked()` holds for it, so every use is
already a move or a view. `^copy` defs must stay out (elab_structs.c:1471-1481
measured two boxes sharing one tail).

---

## 5. Smallest first slice

**Slice: by-value sums and structs that hold lambdas, as locals and as the
value a `set!` replaces.** Cases 1, 2, 4, 5, 6 only; containers stay on the
existing leaves; no `^heap`, no nodes, no generic bodies.

Why this one: every `no-glue` row in the 31 LEAK fixtures is this shape; it
needs no change to stdlib container frees or to hamt.c; the emitter already
writes the two loops needed (`emit_owned_glue_sum_closures`,
emit_expr.c:9816-9850; `emit_owned_glue_struct_fields`, 9950-9982), so the
slice is mostly making them one recursive function and calling it for a
local.

Work:

- `type_owns` for the five cases plus a `tur-drop` Form in `mk_drop`, used
  **only where `osig_type_droppable` is false today** (elab_ownsig.c:565-568),
  so no currently built free changes: about 150 lines in elab_ownsig.c.
- registry + `__tur_drop_<id>` generator + the fold: about 250 lines in
  emit_expr.c, about 10 in stdlib/vec.tur (the probe's fallback body).
- the Binding bit and its check in `let_binding_sum_closure_freeable`,
  `let_binding_struct_scp_handout`, the `vsp` three, and their CPS twins:
  about 60 lines.
- total about 450-500 lines; the existing shape lists are not deleted in
  this slice.

Measure with `bash tools/spike/owned-score.sh --enable=owned-sig`, plus the
count of `osig: unfreed no-glue` lines under `TUR_OSIG_TRACE=1` over the
owned fixtures (9 fixtures, 18 rows today among the LEAK set).

> **Correction (2026-12-18, after the investigation).** The two "likely"
> candidates below are both `^mut` globals that hold lambdas, assigned with
> `set!`. The spike's rule for such a global is to keep the old value and
> warn (a lambda taken out of it may be running), so a free for the type
> would change the warning's wording and not the leak. See "Why programs
> leak" in the plan for the count: of the 11 leaking fixtures whose warning
> is "no free is built yet", ten have a global that holds a lambda and one
> holds only containers. That one is slice 2's.

Expected movement, stated as candidates and not as a prediction:

- LEAK to CLEAN, likely: `owned-closure-sum-let-returned` (72 B / 3; every
  row is `no-glue` on `Box` / `(Option (fn))` globals),
  `owned-sum-local-over-locals-moved` (24 B / 1; `gh : H`).
- LEAK, fewer bytes but probably still LEAK: `owned-unwrap-or-non-container`
  (the generic `unwrap-or` body remains), `owned-global-closure-sums`,
  `owned-global-closure-struct-sums`, `owned-global-generic-sums`,
  `owned-global-struct-sums`, `owned-global-thread-local-closure-sums`,
  `owned-global-thread-local-struct-sums` (each also has `given` rows from
  untracked compositions, which need the classifier half for containers:
  slice 2).
- REFUSED to CLEAN: none expected.
- Any of the above can instead move LEAK to REFUSED: freeing a replaced
  global sum of lambdas makes "a lambda called out of a global while the
  call may assign it" a real use-after-free, so the pass must refuse it
  (plan: "It has to be, the day that assignment frees").
- UNSOUND must stay 0; a double free with a base decider would show here.

A `^mut` local a lambda captures belongs to these two slices as well
(found 2026-12-18): the compiler rewrites it into `(TurMutCell v)`, a generic
`^heap` struct, and the pass has no free for a generic heap struct that
holds a container. A hand-written `(defstruct ^heap Cell [A] (v A))` holding
a vector leaks the same way, with no warning. That is why
`owned-container-in-mut-cell-dropped` leaks.

Slice 2 (containers inside arbitrary sums/structs: the `given` rows, the
`(Result (Vec int) IoErr)` limit) and slice 3 (`^heap` nodes) follow the
same generator; slice 2 is where the classifier replaces `tracked()`'s use
of `osig_type_owns` and the ~1,600 borrowed lines can start to go.

### What could go wrong

- double free against an emitter decider I did not find (section 4, rule 3);
- the CPS / effect path: `lambda_struct_in_effect_fn` (elab_ownsig.c:503-516)
  exists because a free after a value takes a function out of the forms the
  effect backend lowers; a new free has the same effect;
- newly tracked types make more programs subject to the rules: CLEAN
  fixtures that pass today because a type is invisible can become REFUSED;
- a `needs_drop_glue` struct (lambda field makes it one, elab_structs.c:1397)
  is move-only in the base checker and has base glue: the slice must defer to
  `drop_fnfields_<T>` semantics there, not duplicate them.

### Not determined

- How many of the 104 REFUSED and 169 CLEAN fixtures touch a `no-glue` or
  untracked type: I traced only the 31 LEAK ones. Command to get it: the loop
  in this investigation (`TUR_OSIG_TRACE=1 ./build/tur <flags> --enable=owned-sig
  check <input>` and grep `osig: unfreed`), over all `owned-*` fixtures.
- Whether any slice-1 candidate actually reaches CLEAN: nothing was built.
- How much generic code runs unspecialised (case 9), i.e. how often a drop
  typed by a type variable resolves to nothing.
- Whether hamt.c can take a glue id for values without a host-runtime change.
- The base emitter's frees of unnamed temporaries were located
  (emit_expr.c:10058 on) but not audited.
- The call-graph line counts come from a regex parse, not a compiler.
- What frees the `^heap` nodes of stdlib's own types other than the four
  containers; whether any user `^heap` type is shared by design.


## What was built (2026-12-18, after the investigation)

Slice 2, compositions that hold only containers. It differs from the sketch
in section 4 in three ways.

- **It writes Turmeric forms, not C.** `osig_sfree` (in `elab_ownsig_drops.c`'s
  export block, beside `osig_sclass`, which says whether a type can be
  walked) builds a `match` per sum and a field read per struct field, and
  hands the form to the elaborator. The sketch had one generator in the
  emitter. Forms were chosen because the dozen emitter-side frees listed in
  section 2 then see an ordinary program, and because every leaf (a
  container's free, an optional container's, a node's release, a box's
  release) already existed as a form the borrowed shapes use.
- **It is a fallback, not a replacement.** It is asked only where none of
  the four borrowed mechanisms claims the type (drop class 0 becomes 5), so
  no free that existed before changed. The four shape lists are still
  there.
- **It does not take the first slice's types.** A lambda anywhere inside
  stops the walk; so do a type variable, a counted handle, a `^heap` or
  recursive type, a user `^copy` type and a by-value sum inside another
  sum's constructor.

Three layout facts cost time and are not in section 2's table. A field
written as a non-generic node sum has no `full_type`: it is stored as the
node's word with `erased_adt` naming the definition, so the field's type
has to be rebuilt from that (`osig_field_node_type`). The library's
`Result` is `^copy`, so "stop at `^copy`" has to let the library's own
`Result` and `Option` through. And the payload box of an `Option` or
`Result` held by the program's own top-level local is freed by the base
compiler, while the same box in a field, in a nested payload or in a value
a `set!` replaces is not: the generator releases it everywhere but the
first.

Measured: see run 26 and item 2 of "What is next" in the plan. Left: the
first slice (lambdas inside), the element free for a container of such
values, `^heap` and recursive types, thread exit, and folding the four
borrowed mechanisms into this one.

## Appendix: the probe

`a.tur`:

```turmeric
(defdata ^heap Shape (Dot (Vec int)) (Two (Vec int) (Vec int)))
(defdata ^heap Op (Run (fn [int] int)) (Nop))
(defstruct ^heap HS [f : (fn [int] int) n : int])
(defstruct Pt [xs : (Vec int) n : int])
(defopaque IoErr :int)
(defstruct Plain [a : int b : int])

(defn heap-sum-of-containers [] : int
  (let [s (Dot (vec-of 1 2 3))]
    (match s (Dot v) (vec-len v) (Two a b) (vec-len a))))

(defn heap-sum-lambda [k : int] : int
  (let [o (Run (fn [x : int] : int (+ x k)))]
    (match o (Run f) (f 1) (Nop) 0)))

(defn heap-struct-lambda [k : int] : int
  (let [h (HS (fn [x : int] : int (+ x k)) 1)]
    ((. h f) 2)))

(defn struct-elem [] : int
  (let [v (vec-new)]
    (vec-push! v (Pt (vec-of 1 2) 2))
    (vec-len v)))

(defn opt-lambda [k : int] : int
  (let [o (Some (fn [x : int] : int (+ x k)))]
    (match o (Some f) (f 1) (None) 0)))

(defn res-opaque-err [] : int
  (let [r (:: (Ok (vec-of 1 2 3)) (Result (Vec int) IoErr))]
    (match r (Ok v) (vec-len v) (Err e) 0)))

(defn main [] : int
  (println (heap-sum-of-containers))
  (println (heap-sum-lambda 3))
  (println (heap-struct-lambda 3))
  (println (struct-elem))
  (println (opt-lambda 3))
  (println (res-opaque-err))
  0)
```
