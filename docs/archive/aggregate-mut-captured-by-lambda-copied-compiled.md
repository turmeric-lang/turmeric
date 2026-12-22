# aggregate-mut-captured-by-lambda-copied-compiled

> **Resolved 2026-12-15.** The last copying case, a bare `^mut ref`, moves
> into the shared cell too; every engine now gives the interpreter's answer
> for every type the repro and the narrowings below name (a struct or sum
> holding an rc or a ref included). See "Fixed 2026-12-15" at the end.

Severity: low-medium (a different answer on the compiled path and the
interpreter, no diagnostic). A lambda that captures a `^mut` local holding an
rc handle -- directly or inside a struct or sum -- reads the value the local
had when the lambda was made, compiled and under `tur jit` (a closure, bare
or in a struct or sum, moves into the cell since 2026-12-10).
Under `tur --interpret` it reads the local's current value.

Narrowed 2026-12-06: a `^mut` container, plain struct or plain sum
(`Vec`, `MutableMap`, `Map`, `Set`, a struct of numbers, `(Option int)`, a
`defdata` of numbers or containers) now moves into the shared cell, so those
agree on every engine (fixtures `mut-aggregate-captured-by-lambda`,
`mut-aggregate-captured-by-lambda-effects`, `mut-struct-captured-by-lambda-freed`,
`gen-set-captured-mut-struct`). What is left is the types below.

**Narrowed 2026-12-11: a struct or sum holding an `rc` or a `ref` now
moves into the cell too** (direction 2). `cell_plain_data_type` admits an
`rc`/`ref` field; the local moves into the cell, so its own scope-exit field
drop does not run, and what a `set!` replaces and the cell's last value leak
(the cell has no glue for a struct yet) -- never a free of what a lambda
reads. A lambda's own `set!`, a `perform`, and a generator's `set!` agree on
every engine (`mut-owning-field-struct-captured-by-lambda`; the generator
assignment was refused). **Left: a bare `^mut ref`** -- `(let [^mut r (ref 1)
f (fn [] (deref r))] (set! r (ref 2)) (f))` prints `1` compiled and `2`
interpreted -- which needs a cell that owns the box, as the rc cell owns its
count.

Narrowed again 2026-12-06: the first pass admitted a bare container but not
one nested in a struct or sum, so `(Option (Vec int))`, `(Result (Vec int)
cstr)`, `(defdata Bx (B (Vec int)) (E))` and a struct with a Vec field still
copied (`lam` printed `1` compiled, `-1` interpreted; a gen assigning one was
refused). `cell_plain_data_type` now takes a container handle anywhere inside
(`mut-container-sum-captured-by-lambda`). Under `--enable=owned-containers` the
cell's value is never handed to an `^own` slot
(`errors/owned-mut-optc-captured-handed-to-own`) -- before, the copy let a
callee free the Vec a lambda still read -- and the cell's containers leak
rather than drop (`owned-container-in-mut-cell-never-dropped`).

Narrowed 2026-12-09: **a bare closure now moves into the cell** (fix
direction 2, closures only): `cell_elem_type_ok` admits `TY_FN`, so the
repro's second `let` prints `12` on every engine, a generator's `set!` of a
captured `^mut` closure reaches the variable (it was refused), and a
`defer` sees the last value. The two emit sites the 2026-12-06 attempt
found are bridged: a generator's `void *` call-head slot takes the cell's
`(int64_t)` field read through `intptr_t`, and the CPS backend's hoisted
field write stores its int64 slot into the cell's `void *` field the same
way (both were `-Wint-conversion`, an error under clang). What a `set!`
replaces, and the cell's last closure, leak -- never a free of a closure a
lambda may still call. Fixtures `mut-closure-captured-by-lambda` and
`mut-closure-captured-by-lambda-effects`. Still copying: an `rc` or `ref`,
and a struct or sum holding a closure or an rc (the repro's first and third
`let`s print `11` and `1` compiled). Separately, `tur --interpret` ran a
`^multishot` handler over such a lambda on the one-shot fiber (fixed
2026-12-09, below).

Narrowed 2026-12-10: **a struct or sum holding a closure now moves into the
cell too** (direction 2 again). `cell_plain_data_type` admits a closure
field, and no longer refuses a type for its drop glue alone: the other
sources of drop glue -- an rc, ref, weak or `any` field, a recursive field,
an owning nested aggregate -- are refused field by field, which leaves the
closure fields a struct frees. The original binding is moved into the cell
(the struct is move-only), so nothing frees its closures at scope exit; what
a `set!` replaces, and the cell's last value, leak, as for a bare closure.
Dropping the last value at the cell's free is not safe yet: a read of the
alias copies the struct out, and that copy can be returned or stored, so the
cell does not know it is the last owner. The repro's first `let` prints `12`
on every engine; a generator's `set!` of such a local is accepted (it was
`errors/gen-set-captured-mut-closure-struct`, refused). Pinned by
`tests/fixtures/mut-closure-struct-captured-by-lambda` (a struct handed back
out of the `let`, a lambda that replaces the struct holding it while it
runs, a `defer`, a perform, a generator, a sum). What still copies is an
`rc` or `ref`, and a struct or sum holding one (the repro's third `let`).

Narrowed 2026-12-10 (again): **an rc now moves into the cell** (direction
1, for rc). The generic `TurMutCell` holds it after all: the cell
constructor takes the local's count over (`own_carry_for_arg`, as `some`
does) and the local is marked moved, so its own scope-exit release does not
run. The cell owns that count from then on:

- its `set!` releases the rc it replaces (`emit_set_field_stmt` and the
  interpreter's `turi_set_field_release_old`, keyed on the written value's
  type, since the generic field is `A`), and a borrowed source -- a field
  read, a global, a borrow -- is cloned;
- every free of the cell releases the last (`emit_mut_cell_box_free`: the
  `let`'s free on each exit, a lambda env that owns the cell, the share
  glue), and the interpreter releases it where the `let` frees it
  (`emit_let_rc_cell_released`, shared by both engines, in
  `drop_glue_exits.h`; such a `let` takes the interpreter's non-tail path);
- a read of the cell that its `let` hands out as its result takes a count
  of its own (`elab_rc_cell_tail_clone`).

The repro's third `let` prints `2` on every engine. Pinned leak-checked by
`tests/fixtures/mut-rc-captured-by-lambda`, and under a `handle` by
`mut-rc-captured-by-lambda-effects` (leak-checked since the CPS backend
reaps its cells:
[cps-mut-cell-never-freed](cps-mut-cell-never-freed.md)). **Still copying:**
a `ref`, and a struct or sum holding an rc or a ref (`cell_plain_data_type`
refuses those fields).

## Repro

```turmeric
(defstruct H [f : (fn [int] int)])
(defn main [] : int
  (let [^mut h (H (fn [x : int] : int (+ x 1))) f (fn [] : int ((.f h) 10))]
    (set! h (H (fn [x : int] : int (+ x 2))))
    (println (f)))
  (let [^mut g (fn [x : int] : int (+ x 1)) f (fn [] : int (g 10))]
    (set! g (fn [x : int] : int (+ x 2)))
    (println (f)))
  (let [^mut r (rc/of 1) f (fn [] : int (deref r))]
    (set! r (rc/of 2))
    (println (f)))
  0)
```

As filed, `tur run` printed `11 11 1` and `tur --interpret` `12 12 2`; all
three lines now print the interpreter's answer.
Flag-independent. A generator that `set!`s such a local is refused instead
(`errors/gen-set-captured-mut-closure-struct`), since a gen's copy would make
the assignment reach nothing.

## Root cause

`elab_let_mut_to_cell` (`src/compiler/elab_forms.c`) promotes a captured
`^mut` into a `TurMutCell` only when `cell_elem_type_ok` admits its type:
numbers, bool, cstr, sym, `any`, the containers, and structs and sums whose
fields are those (`cell_plain_data_type`). A closure, an rc or a ref keeps
the copying behaviour, because its scope-exit ownership -- the closure's env
free, the rc release -- is not yet moved onto the cell, and a `set!` through
the cell would have to free (or release) what it replaces. The interpreter
shares every captured binding, so the engines answer differently for these.

## Fix directions

1. Admit closures and rc handles to the cell: the cell's write releases what
   it replaces (rc: `rc_release`; closure: the env free, deferred while the
   closure may be running, as a closure global's `set!` already is), and the
   cell's scope-exit free (and the env free of the lambda that owns the cell)
   drops the last value.
2. A cheaper stopgap with the same answer on both engines: promote them and
   leak what a `set!` replaces (a leak, never a use-after-free).
3. Or refuse a lambda capturing such a `^mut` that a later `set!` reassigns,
   so a program cannot silently depend on which engine runs it.

Tried 2026-12-06 (direction 2, closures only): admitting `TY_FN` in
`cell_elem_type_ok` gives the interpreter's answer for a lambda, a loop, a
lambda's own `set!`, a `defer`, a gen and a performing function, with no
use-after-free under ASan (the closures a `set!` replaces leak, and so does
the cell's last). Two emit sites are not ready for a `void *` cell field and
must be fixed first, since clang makes `-Wint-conversion` an error: a gen's
state slot for a call through the cell is assigned the `(int64_t)` field read
(`__g->__call_head_N = (int64_t)(cell)->v`), and the CPS backend's hoisted
field write stores its `int64_t` slot into the field (`cell->v = slot`).
Under `--enable=owned-containers` a push of the cell's closure is then
refused (E0719), as it must be while the cell still holds it.

Tried 2026-12-09 (direction 1, rc): admitting `TY_RC` in `cell_elem_type_ok`
(and past the `b->is_unique` gate, since an rc local is move-only) stops at
the cell constructor itself: `(TurMutCell r)` is refused with "cannot store
an owning value (rc) in a collection", because `TurMutCell` is the generic
`(defstruct ^heap TurMutCell [A] (v A))` and an rc crossing a type-variable
slot is erased to the int64 carrier, which has no room for the count. So the
rc half needs a cell of its own -- a non-generic `TurRcCell` whose field is
an rc, so the env fill retains and the field read is typed -- plus the
release on the paths that free a cell today, which all go through
`emit_mut_cell_box_free` (`src/compiler/emit_expr.c`): the `let`'s
scope-exit free, the env glue of a lambda that owns the cell
(`emit_owned_capture_release`), and the share glue. A `set!` through the cell
releases what it replaces, as a plain rc local's `set!` already does.

Tried 2026-12-10 (the cell for an rc, with a user-level stand-in): a
`(defstruct ^heap RcCell [A] [v : rc<A>])` does not elaborate a store, since
`rc<T>`'s type holds its inner as a TypeKind plus an ADT def
(`Type.as.rc`), with no room for a type variable -- the field reads as
`rc<?>` and `(set! (.v c) (rc/of 2))` is refused. Even the non-generic
`[v : rc<int>]` was refused the same way: an rc or weak field over a scalar
recorded only its storage kind. That half is fixed (the field's full type
now carries the inner kind, `elab_structs.c`; the store releases the rc it
replaces, pinned leak-checked by `tests/fixtures/rc-scalar-field-set`). So
the cell needs either an rc type that can carry a type variable, or a cell
type per payload (`rc<int>`, `rc<Node>`, ...) made when the local is
promoted; then the releases on the free paths above. Note that `tur
--interpret` does not release the rc a `set!` replaces -- of a local or a
field -- so a strong count read after one differs from the compiled count.

**Fixed 2026-12-09: the interpreter's `^multishot` gap above.** It was not
specific to the cell: the plain `let` twin, `(let [g (fn ...) f (fn [] (g
10))] (let [t (perform (Pick))] (+ t (f))))` under `(Pick [] ^multishot k)`,
fell back the same way, naming `f`'s lambda (`TURI_TRACE_FIBER_FALLBACK=1`):
`ws_capturable`'s `EX_CLOSURE` arm refuses a lambda whose body
`ws_has_perform` cannot clear, and that scan read every call as "may
perform". (The compiled path refused that program outright until the same
day: cps-local-fn-alias-or-lambda-called-in-place-refused.) Now the scans'
`let` arms record each immutable local bound to a lambda whose body performs
nothing (`ws_note_pure_local`, `src/turi/eval.c`), and a captured `^mut`'s
cell when its first value is such a local and every write to it, lambdas
included, stores such a lambda (`ws_note_pure_cell`). A call through one of
those, with perform-free arguments, performs nothing -- including the
call-head temp a call through the cell reads, `(let [__call_head_N (.v
cell)] (__call_head_N 10))`. Pinned by the multishot line of
`mut-closure-captured-by-lambda-effects` (223 on every engine) and by
`cps-pure-lambda-called-from-closure`.

Found writing `owned-deep-sum-mut-local-viewed` (owned-containers-plan P5).

## Fixed 2026-12-15: a bare `^mut ref`

`(let [^mut r (ref 1) f (fn [] (deref r))] (set! r (ref 2)) (f))` printed `1`
compiled and under `tur jit`, `2` interpreted. A `ref` binding is linear, and
the cell promotion skipped linear bindings. The generic `TurMutCell` also
refused an owning `ref` in its `A` slot ("cannot store an owning value (ref)
in a collection"). Now:

- `cell_elem_type_ok` admits `TY_REF`, and the promotion takes a linear
  `ref` (`src/compiler/elab_forms.c`). The local is marked moved, so its own
  scope-exit `drop!` does not run.
- The cell constructor's argument has a carry of its own, `OWN_CARRY_CELL`
  (`src/compiler/elab_call.c`). It is a BORROW for an rc, as before, and the
  one crossing a `ref` box may make. The emitter casts the pointer
  (`EX_REINTERPRET`, `src/compiler/emit_expr.c`).
- The cell frees boxes only when nothing else can hold one
  (`elab_ref_cell_lent_only`, `Binding.ref_cell_frees`): every use of the
  cell, in the `let` and in each lambda that captures it, is a read under
  `deref`, or a `set!` of a fresh `(ref ...)`. Then its `set!` frees the box
  it replaces (`emit_set_field_stmt`, after the new value is built), and its
  free frees the last (`emit_mut_cell_box_free`). Any other use, such as a
  read handed to a function or a `set!` of another local's box, keeps both:
  a leak, never a double free.

Fixtures: `mut-ref-captured-by-lambda` (the let's `set!`, a lambda's own
`set!` reading the box it replaces, a `defer`; leak-checked, clean) and
`mut-ref-captured-by-lambda-kept` (a lambda that outlives its `let`, a box
handed to a function that frees it, a `set!` of another local's box; the
same answer on every engine, leaking rather than freeing). A struct or sum
holding an rc or a ref already agreed on every engine (probed 2026-12-15:
`(RH (rc/of 1))`, `(FH (ref 1))`, a `defdata` and `(some (rc/of 1))`). What
such a cell's `set!` replaces still leaks, as noted above.

What is left is memory only, and filed elsewhere: a lambda over the cell
that outlives its `let` frees its env but not the cell
([closure-stored-beyond-its-let-has-no-owner](../reported/closure-stored-beyond-its-let-has-no-owner.md)),
and an aggregate cell's replaced and last values leak.
