# A value stored in a container has no owner, so what it owns is never freed

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/container-elements-have-no-owner.0.tur` leaks 80 B with no flag, leaks 48 B with `owned-containers` and leaks 48 B with `owned-sig`. Of the 3 fixtures this report names, built with `owned-sig` and none of their own flags: 1 run clean, 1 leak, 1 are refused. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh container-elements-have-no-owner`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

**Severity: low (a leak per stored element, only where a program frees its
container or would have).** Filed 2026-11-28 to hold the one question two
reports were left with once everything else in them was fixed:

- [byvalue-recursive-shared-copies-leak](../archive/byvalue-recursive-shared-copies-leak.md)
  (item 2): a by-value recursive ADT element's SPINE;
- [fn-param-at-type-variable-slot-boxed-per-call](../archive/fn-param-at-type-variable-slot-boxed-per-call.md)
  (the stored shape): the 32 B fat-handle box a `(fn ...)` parameter is put
  in at a type-variable slot, when that slot is `vec-push!`'s element.

Neither is a hole in an analysis. A container does not own what its elements
own, so there is nobody to free it.

**Planned, 2026-11-30:**
[owned-containers-plan](../upcoming/owned-containers-plan.md). A container
owns its elements by type: a push moves the value in, a read borrows, and a
container local is dropped at scope exit. The fix directions below are the
notes that plan starts from; its phase P1 is the scope-exit release of a
non-escaping `Vec` local, and P4 is the generic push this report found
hardest.

**P1 built, 2026-12-01, under `--enable=owned-containers`.** A fresh `Vec`
local whose elements own nothing (scalars, `cstr`, plain by-value structs) is
dropped at scope exit when it stays in its `let`
(`tests/fixtures/owned-vec-local-dropped`). Nothing in this report's repro
changes yet: both of its containers hold OWNING elements (a recursive spine,
a closure), which is P2.

**P2-P5 so far, 2026-12-01.** A local `Vec` of closures drops its closures
(P2), and `MutableMap`, `Map` and `Set` locals are dropped at scope exit too
(P5; a `MutableMap` drops its closure values, a `Map` does not). This
report's first container (a recursive spine) and a container kept in a struct
or a global are still open.

## Repro

```turmeric
(defdata Lst [] (Cons [hd : int tl : Lst]) (Nil))

(defn stash [d : (fn [int] int) v : (Vec (fn [int] int))] : int
  (vec-push! v d)
  1)

(defn plus1 [x : int] : int (+ x 1))

(defn main [] : int
  (let [v (vec-of (Cons 1 (Cons 2 (Nil))))]
    (vec-free v))                ; the element's two boxes leak
  (let [fs : (Vec (fn [int] int)) (vec-new)]
    (stash plus1 fs)
    (vec-free fs))               ; the 32 B box `stash` pushed leaks
  0)
```

Measured 2026-11-28 under `tests/run-leak-check.sh`'s flags: 80 B in 3
allocations -- the 32 B box `stash` pushed, and the element's two 24 B boxes.

Pinned today by `tests/fixtures/byval-recursive-adt-shared-copy-not-freed`
(`known-leak`, 128 B in 5 allocations: its `Vec`, which it never frees, the
buffer, and the element's spine) and by
`tests/fixtures/fn-param-through-type-variable-slot` (not leak-checked: its
`via-vec` and `keep` boxes, and the `Vec`s that hold them).

## Root cause

- **A compiled `Vec` local is not freed at scope exit** -- `vec-free` is the
  explicit release, and a region reclaims a non-escaping one. A program that
  never calls `vec-free` leaks the container and everything in it, by design.
- **`vec-free` releases slots, not what an element owns.** `vec-free-o`
  (`stdlib/vec.tur`) frees the buffer and, through its `owned` bits, a wide
  by-value element's box (bit 0, `tur-vec-elem-wide?`) and an `rc` element's
  count (bit 1, `tur-vec-elem-rc?`, whose matching increment is stamped at the
  push site by `own_carry_for_arg`, `src/compiler/elab_call.c`). Nothing walks
  an element's own drop glue: a recursive element's spine (`drop_localowned_<T>`)
  or a fat closure handle (`TUR_CLOSURE_DROP`).
- **Not every element is the container's to free.** An element can be pushed
  from a value something else still owns -- a `^borrow`, a global, another
  container's element, a let-bound closure its `let` drops -- and copied out
  again by `vec-get` as a shared view. An element drop at `vec-free` is sound
  only once every way in hands the container an owner.

## Fix directions

**Why an element-drop bit alone is unsound (checked 2026-11-28).** `vec-free-o`'s
bit 0 already assumes each wide element's box is the Vec's alone, and that
holds because the escaping bridge mallocs a fresh box at every push. A spine
drop would assume the box's SPINE is the Vec's alone too, and nothing makes
that so. Three ways a shared spine gets in:

- `(vec-push! w (vec-get v i))` -- `vec-get` hands back a shallow copy of
  the element (a shared view), and the push boxes that copy: two Vecs, one
  spine, and both `vec-free`s would free it.
- a `^borrow`, a global or a binder of one passed to a GENERIC by-value
  parameter -- `(defn add [A] [v : (Vec A) x : A] (vec-push! v x))` called
  as `(add v xs)` -- crosses into code where the value is only an `A`.
  Clone at the borrow (`call_arg_needs_spine_clone`, `src/compiler/elab_call.c`)
  refuses a type-variable parameter, because the provenance tracks none.
- generic code moving `A` values between containers: the emitter specializes
  a generic body after elaboration (`mono_specs.c`, ABI specialization), so
  no elaboration-time copy can be inserted in the `T` instance.

So the element drop needs the push to receive an owner on EVERY path,
generic ones included, before it may run.

- **Spines: drop at `vec-free`, own at the push.** Bit 2 of `owned` for an
  element type `emit_own_adt_of` accepts: `vec-free-o` runs
  `drop_localowned_<T>` on each element box before freeing it, and
  `vec-set!` / `vec-drop-last!` on the element they discard. The push site
  must then hand over an owner: a moved owned value already is one; a shared
  view gets the deep copy clone at the borrow added for consuming parameters
  (`elab_clone_shared_spine`, `clone_localowned_<T>`), which today refuses a
  type-variable parameter such as `vec-push!`'s `val`.
- **Closure handles: the same, for the boxes the container mints.** A box an
  `EX_POLY_TO_FAT` makes at the push is the container's alone and can be
  dropped by it; a handle pushed as-is (a let-bound closure, a parameter) is
  not, and closures have no clone glue, so those keep the status quo. The
  element bit then has to know which slots it minted -- or the push wraps
  every handle in a box of its own, which is the case the poly carrier
  already pays for.
- **Scope-exit release of a non-escaping `Vec` local** is the larger half: it
  is what makes either of the above matter in a program that does not call
  `vec-free`.
