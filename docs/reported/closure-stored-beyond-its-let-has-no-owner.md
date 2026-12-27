# A closure stored where it outlives its `let` is never freed

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/closure-stored-beyond-its-let-has-no-owner.0.tur` runs clean with no flag, runs clean with `owned-containers` and runs clean with `owned-sig` (which says TUR-W0731); `tools/spike/reports/closure-stored-beyond-its-let-has-no-owner.1.tur` leaks 80 B with no flag, runs clean with `owned-containers` and runs clean with `owned-sig`. Of the 50 fixtures this report names, built with `owned-sig` and none of their own flags: 20 run clean, 17 leak, 12 are refused, 1 have a memory error. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh closure-stored-beyond-its-let-has-no-owner`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

## What remains

As of 2026-11-30. Everything under "What was fixed" is the dated record of
the narrowings so far; this section is the whole of what is still open.

**1. A closure kept in a vec or a global.** In progress under
`--enable=owned-containers` (2026-12-01): a local `Vec` of closures that
stays in its `let` now drops them at scope exit, every push being a move
and every read a borrow (`tests/fixtures/owned-vec-closures-dropped`). A
closure in a Vec kept in a struct or a global, or freed with an explicit
`vec-free`, still leaks. Tracked by
[owned-containers-plan](../upcoming/owned-containers-plan.md): a container
owns its elements by type (a store moves the value in, a read borrows, a
container local is dropped at scope exit). This covers:
- repro 2 below, a closure stored in a global or pushed into a vec;
- `closure-slot-ptr-void-param-sinks`'s closure, pushed into a vec and stored
  in a struct (24 B);
- a struct or closure in a global that is then overwritten: 24 B per
  overwrite (`closure-arg-owned-by-result-struct-kept`'s `park`);
- [container-elements-have-no-owner](container-elements-have-no-owner.md),
  the same question for an element's spine.

It is the item real code needs: the closures turmeric-spices keeps go to
reactors, route tables and spawned bodies, and none of the work below
changed a spice's frees except one cell.

**2. Two lambdas over one `^mut` cell that live apart.** Not started, no
plan yet. One returned and one stored cannot share an owner statically, so
the cell needs a reference count: taken when a capturing env is built,
released by the env's drop glue and by the cell's `let`. Pinned by
`mut-cell-owned-by-its-one-lambda-kept` (`apart`). The same count would
cover the other cell refusals there: a lambda per loop turn, a lambda built
on one branch, and a `let` that reads the cell after handing its lambda on.

**3. A lambda handed to a callee that keeps it somewhere other than its
result.** Not started. A spawn that can park, or whose result may view a
capture, needs the consume mask of fix direction 5 below. Pinned by
`async-fn-param-spawn-held`. The plan in item 1 settles how a consuming
parameter is declared; this is the inferred form of the same thing and
should reuse its calling convention.

**4. Small refusals.** Each is a leak that is pinned in a known-leak fixture
and needs no new design. None has shown up in real code.
- One constructor per branch of an `if` or `match` for a `let`-bound lambda
  (`closure-moved-to-its-destination-kept`, `branchy`).
- A constructor function not proven to return once: it calls inline C, or
  calls a function not proven to (`closure-arg-owned-by-result-struct-kept`,
  `stamped` and `probe`).
- A constructor function that holds the lambda on one path only: the other
  path's env is not freed (same fixture, `maybe`).
- A generic call that does more than hand its argument back, for ownership
  (`closure-handed-back-by-either-argument-kept`).
- The remaining refused moves and captures (`closure-move-refused`,
  `closure-env-owns-capture-refused`, `closure-moved-into-result-struct-kept`,
  `closure-struct-partly-owned-kept`,
  `mut-cell-shared-by-struct-lambdas-kept`).

**Found on the way, and fixed 2026-11-30:**
[vec-fn-element-bound-by-let-is-called-as-a-bare-fn](../archive/vec-fn-element-bound-by-let-is-called-as-a-bare-fn.md),
a segfault when a closure read out of a `Vec` was bound by `let` and called.

**When this report can be archived.** Item 1 leaves with its plan. Items 2
and 3 each want a report or plan of their own once someone starts them; item
4 can stay behind as known-leak fixtures. When 2 and 3 have a home, this
report is done.

## What was fixed

**A `^mut` cell and its one lambda, 2026-11-30 (after the two below).** A
cell captured by a lambda that leaves its `let` had an owner only when that
lambda was the `let`'s result, or sat in the struct the `let` returns.
Anywhere else it leaked, 8 B a call:

```turmeric
(defn acc [start : int] : Holder
  (let [^mut n start]
    (wrap (fn [x : int] : int (do (set! n (+ n x)) n)))))
```

The cell's own `let` cannot free it, because the lambda still reads it, and
nothing else did. Where the lambda goes never mattered, though. Its env is a
sound owner when it is the cell's only holder and is built exactly once per
cell (`fnfield_decide_cell_single`, `src/compiler/elab_forms.c`):
- **One lambda captures the cell, and the cell is named nowhere else in the
  `let`.** The checks the other owned cells pass apply
  (`closure_cell_capture_can_be_owned`): nothing inside that lambda captures
  the cell again, no inline C touches its env, and its result cannot view
  the capture.
- **The lambda is evaluated exactly once on the way from the cell's
  binding** (`fnfield_cell_lambda_at`): a later binding's init or the body,
  through a `do`, a nested `let` and the arguments of a call, with
  everything else evaluated there pure. So neither a loop nor a multi-shot
  resume can build two envs over one cell. An `if`, a `match` or a loop
  around the lambda is not followed: on a path that builds no lambda the
  cell would have no owner.

Whoever drops the env then frees the cell: the lambda's own `let`, a struct
it was moved into or handed to (below), a caller it was returned to. If
nothing drops the env, both leak, as the cell alone did.

That includes a lambda its own `let` frees. The cell's scope-end free
(mut-cell-is-never-freed) already required that env to be freed, and every
env is freed through its drop glue, so the cell goes exactly when it did.
It also goes on the CPS path now, where it never did: the entry boundary
reaped the env and left the cell. `(let [^mut n 0 f (fn ...)] (call3 f))`
leaked 8 B whenever the backend lowered the `let`.

A cell its env owns needs no hand-over to a shared spawn env either: the
share glue runs the env's own glue at zero (`let_share_cells`,
`src/compiler/emit_expr.c`).

**Checked against the previous commit:** every fixture's emitted C.
- In `async-let-bound-body-env-kept`, `async-shared-env-mut-cell` and
  `sum-closure-payload-dropped` the cell's free moves from the `let`'s
  scope end into the env's glue. All three were leak-clean and still are.
- `seq-builders-repeatedly` gains the free in an env's glue. That env is
  never dropped, so it leaks the 112 B it did.
- `errors/tailcall-let-release-live` pins WHY a `^tailcall` is refused: its
  `let` releases a cell. That cell had one lambda, so the env owns it now,
  and the refusal (still TUR-E0716) named the `fn`-typed binding instead.
  The fixture's `let` now reads the cell itself, which keeps the cell the
  `let`'s to free; both compilers give the pinned text for it.
- No `expected.c` snapshot changes, `bash tests/run.sh` passes, and every
  `requires.leak-check` fixture is clean or leaks what its marker records.
- turmeric-spices (`880604a`): one file changes, `html/tests/transform.tur`.
  `no-scripts` binds `^mut in-script` and hands its one lambda to
  `html-sax-transform`; the cell's free joins that env's glue. Only the
  glue changes, so the cell goes when the env already did. Not run under a
  sanitizer here: the html spice's lexbor dependency was not fetched.

`tests/fixtures/mut-cell-owned-by-its-one-lambda` pins it (leak-checked; 856
B in 107 allocations on the previous commit). `-kept` (known-leak, 232 B
before and after) holds the refusals, and `main` calls through every lambda
afterwards:
- two lambdas over one cell that live apart (that needs a counted cell);
- a lambda per turn of a loop over one cell;
- a lambda built on one branch only;
- a `let` that reads the cell after handing the lambda on;
- a perform between the cell and the lambda, answered twice.

**A move to the lambda's one destination, 2026-11-30 (after the struct that
takes its argument over, below).** The move into a struct looked in two
places: the next binding's constructor and the constructor the `let`
returns. Nothing in the reasoning needs the constructor to be there. `(let
[cap (fn ...) ...] BODY)` is `BODY` with the lambda written where `cap` is
named, when `cap` is named exactly once and nothing evaluated between the
binding and that mention could run it twice. So a lambda is now moved
wherever its one mention is (`fnfield_decide_far_move`,
`src/compiler/elab_forms.c`):

```turmeric
(let [cap (fn ...)  n (twice k)  h (Holder cap n)] (keep h))  ;; further down
(let [cap (fn ...)] (let [h (Holder cap 1)] (keep h)))        ;; a nested let
(let [cap (fn ...)] (keep (Holder cap 4)))                    ;; an argument
(let [cap (fn ...)] (do (twice k) (Holder cap 5)))            ;; a do's last item
(let [cap (fn ...)] (wrap cap))                               ;; a constructor function
```

`fnfield_far_holder` finds the call that takes `cap` in. It walks only what
is evaluated exactly once on the way:
- later bindings and the body;
- a `do`'s items;
- a nested `let`;
- the argument of a call whose result is fresh when that argument is
  (`fresh_fnfield_via_param_mask`: `(keep (Holder cap 4))`).

Everything evaluated before the mention must be a name, a literal, a lambda
or proven pure (`rt_expr_is_pure`), and so must the holder's other
arguments. The holder is one of:
- a by-value struct constructor with `cap` in one boxed closure field;
- a call that stores a `^fat` parameter's handle in the struct it returns,
  when the callee returns exactly once;
- a call whose result takes the parameter over behind a re-pack box
  (below). The emitter hands it the env, as it does for a lambda written at
  the call.

`cap` must be named once in the whole `let`, never called, and must escape
by the more permissive walk, so its own `let` would not free it anyway.

`tests/fixtures/closure-moved-to-its-destination` pins it (leak-checked; 2640
B in 110 allocations on the previous commit), including a struct built
before a multi-shot perform. `-kept` (known-leak, 120 B before and after)
holds the refusals:
- one constructor per branch of an `if` (a move has one destination);
- a binding in between that prints;
- a constructor function whose other argument prints;
- the lambda in two fields of one struct;
- a lambda called after its struct was handed on.

One existing fixture leaks less: `closure-moved-into-result-struct-kept`'s
`sib`, `(let [f (fn ...) g (fn [] (* (f) 10))] (Two f g))`, went from 48 to
24 B. `g` is named once, so it is moved in alone and the struct owns that
field; `f`, which `g` captures, is named twice and still has no owner.

**Checked for both changes, against the previous commit:** every fixture's
emitted C.
- The four new fixtures and `closure-moved-into-result-struct-kept` (above)
  differ.
- `fn-param-stored-in-struct-field` hands one lambda to its struct: 24 B
  before, leak-clean now, and it carries `requires.leak-check`.
- `carrier-fn-param-in-ctor-fn-field` hands over one of three: 80 B before,
  56 B now.
- `fnfield-read-kept-not-freed` and `fnfield-struct-holder-closure-freed`
  differ only in the box's header name. Both were leak-clean and still are.
- The two `r7rs-tail-calls` fixtures differ only in `#line` paths.
- No `expected.c` snapshot changes (`regen-snapshots --check`: 162 up to
  date), `bash tests/run.sh` passes (4464), and every `requires.leak-check`
  fixture is clean or leaks what its `known-leak` marker records.
- turmeric-spices (`880604a`, 822 files that emit): none changes. The
  closures the spices keep go to a reactor, a route table or a spawned
  body, not to a by-value struct a function returns, so those still wait on
  the vec/global and consume items below.

**A struct that takes its argument over, 2026-11-30 (fix direction 5, the
caller's half).** The commonest way a closure gets into a struct had no
owner at all:

```turmeric
(defn wrap [f : (fn [int] int)] : Holder (Holder f 1))
(let [h (wrap (fn [x : int] : int (+ x k)))]
  ((.run h) 10))
```

`wrap` stores its `(fn ...)` parameter behind a fresh re-pack box
(`EX_POLY_TO_FAT`: `{ shim, fn, env }`). The box is the struct's own, and
`h` frees it, but it owned nothing: the env stayed "the caller's". A lambda
written at the call has no binder to be that caller. So the env leaked, 24
B a call, whether the struct stayed in its `let` or left.

Now the caller hands the env to the struct once the call has returned:
- **The box says what it is.** A re-pack box that a constructor function
  stores in a struct field (`poly_to_fat_.field_sink`) gets a named header,
  `__tur_polybox_drop`, where it had NULL. Both free the box.
- **The caller adopts.** After the call, each boxed closure field of the
  hoisted result is offered the env (`__tur_polybox_adopt`,
  `adopt_pending`, `src/compiler/emit_expr.c`). The one whose box holds it
  gets the header `__tur_polybox_drop_env`, which drops the env and then the
  box. Whoever frees the struct's closures then frees the lambda.
- **The check is made at run time.** The handle must be a re-pack box, and
  must hold that very env. A struct that turned out not to hold the lambda
  adopts nothing: a leak, never a second free. A `^fat` parameter is stored
  as the handle itself, which the struct already owns
  (`fresh_fnfield_via_param_mask`).

The caller adopts when (`elab_call_result_takes_closure_arg`,
`src/compiler/elab_forms.c`):
- the call is a static call of a global Turmeric defn whose result is a
  by-value struct with a boxed closure field;
- the callee keeps that parameter nowhere but its result
  (`fnfield_ret_param_mask`), and does not merely call it;
- the callee returns exactly once (`fnfield_returns_once`). A body that
  could perform, or reach a re-entrant continuation, could return twice:
  two structs, each with a box over the one env. The walk admits values,
  constructors, lambdas, the control forms over those, printing and
  arithmetic, anything proven pure, and a static call of a defn whose own
  body passes. It also admits a direct call of one of the callee's own
  parameters, `(let [n (f 1)] (Holder f n))`, when the function the caller
  passed there returns once by the same walk;
- the argument is a capturing lambda written at the call, or a `let`-bound
  one moved into it (above).

Only a box stored in a struct field is named. An fn value that carries an
effect is refused there, so the CPS fat dispatch, which probes slot 1 of a
NULL-headered box, never needs to recognise the new header, and no
`expected.c` snapshot changes.

`tests/fixtures/closure-arg-owned-by-result-struct` pins it (leak-checked;
1464 B in 61 allocations on the commit before this work). It covers the
struct returned, kept in a `let`, built through a second constructor
function, bound to a local first, two lambdas into one struct, one
constructor per branch, a `^copy` struct and its copy, 50 in a loop, a
struct built before a multi-shot perform, a callee that prints before it
builds, and one that calls the function it was handed. `-kept` (known-leak;
160 B before, 136 B now) holds what is not handed over:
- a callee that calls an inline-C function before it builds (inline C is
  not proven to return once);
- a callee that calls its parameter, handed a lambda that calls a closure
  it captured (that call is not proven to return once);
- a callee that holds the lambda on one path only: on the other path the
  env is not freed;
- a callee that keeps a copy of its struct in a global;
- a struct the caller puts in a global that is then overwritten.

**A parameter handed to the result once per path, 2026-11-30.** `(if c
(borrowed k f) (direct k f))` puts `f` in the struct it returns on either
path, but `fnfield_ret_param_mask` -- the escape walk's "this argument is
in the result and nowhere else" -- wanted `f` named exactly once in the
body, so the caller's closure read as kept and leaked. A parameter named
more than once now counts when every mention is one through which a tail
holds it: one per branch of an `if` or a `match`
(`fnfield_tail_hold_nodes`). The mentions are counted as distinct nodes, so
a struct returned on both paths cannot cover for a second one stored
elsewhere. `closure-struct-partly-owned` gains `either`, `by-match`, and two
refused shapes whose closure lives on in a global (24 B on the previous
commit). No fixture's emitted C changes otherwise, and no turmeric-spices
file does.

**A struct that owns some of its closure fields, 2026-11-30 (later still).**
A struct built from a lambda of its own beside a caller's closure was owned
by nobody:

```turmeric
(defn borrowed [k : int ^fat f : (fn [int] int)] : P
  (let [cap (fn [x : int] : int (* x k))
        h   (P cap f)]
    h))
```

Ownership was all or nothing. `h` could free `cap` only by also freeing
`f`, which is the caller's, so the move of `cap` into `h` was refused and
`cap` leaked, 24 B a call. A plain `(fn ...)` parameter never had the
problem: it is stored through a fresh box (`EX_POLY_TO_FAT`), which counts
as the struct's own. A `^fat` parameter, or one of a type the backend passes
as a fat handle, is the caller's handle itself.

Now ownership can be partial:
- **A binder owns a mask of fields** (`Binding.fnfield_part_mask`): those
  its init built or had moved in.
- **A function hands a mask to its caller** (`fresh_fnfield_part_mask`):
  the fields fresh on every path of its result.
- **The masks are settled as the whole-struct answers are:** a greatest
  fixed point over every `let` and function (`fnfield_resolve_partial`,
  `src/compiler/elab_forms.c`).
- **A binder that owns a mask frees exactly those fields** when no copy
  outlives its scope and the body moves none out. The direct emitter writes
  `if ((h).run) TUR_CLOSURE_DROP((h).run);` per field, and the CPS reap
  registers just those fields (`drops_fn_field_part`, `_reaped`).
- **The move no longer needs the other closure fields to be fresh**, so
  `cap` moves into `h`, and `borrowed`'s caller frees it.

A full owner is unchanged, and a struct capture-owned by a lambda's env must
still be a full owner.

`tests/fixtures/closure-struct-partly-owned` (leak-checked; 792 B in 33
allocations on the previous commit) covers:
- a moved lambda;
- one written at the constructor;
- one through a second call;
- one built per turn of a loop the CPS backend lowers.

`closure-move-refused`'s `borrowed` is freed now, and that is the only other
fixture whose emitted C changes. No turmeric-spices file changes.
`closure-struct-partly-owned-kept` (known-leak) holds what is still not
freed:
- a field replaced with `set!`;
- an owned field kept in a global;
- the struct kept in a global;
- `either`, which names its parameter on two paths
  (`(if c (borrowed k f) (direct k f))`), before the next narrowing (above)
  made the caller's closure free too.

**Lambdas moved into the struct a `let` returns, 2026-11-30 (last of the
day).** `(let [f (fn [x : int] : int (+ x k))] (Holder f 1))` leaked `f`. The
struct leaves with the `let`'s value, so `f`'s own `let` may not free it, and
the move into a struct only looked at the next binding's constructor, never
at the one the `let` returns. Now every lambda the `let` binds and names only
as an argument of the returned constructor is moved into it, all of them or
none (`fnfield_decide_body_move`, `src/compiler/elab_forms.c`). The struct is
then owned exactly as `(Holder (fn ...) 1)` would be, by whoever takes the
`let`'s value.

The same conditions as the move into the next binding apply:
- each lambda is named exactly once in the whole `let`;
- every other closure field is fresh;
- the constructor's other arguments, and every binding after the first
  lambda, are pure, so a multi-shot resume cannot build two structs around
  one lambda;
- each lambda escapes by the more permissive walk.

The let-bound counter, `(let [^mut n 0 inc (fn ...) get (fn ...)] (Counter inc
get))`, then shares its cell as the counter above does: the first lambda
moved into the struct owns it (`closure_cell_capture_can_be_owned`). The cell
may now be bound anywhere before them, as long as every binding after it is
pure.

`tests/fixtures/closure-moved-into-result-struct` and `-cps` pin it
(leak-checked; 6600 B in 309 allocations and 120 B in 5 on the previous
commit). They cover a single lambda, two, one through `ident`, a `^copy`
struct, an outer `let` that takes the result, a counter, and 50 factories in
a loop. `-kept` (known-leak) holds the refusals:
- a lambda named twice;
- a lambda captured by its sibling;
- a caller's closure beside it;
- a perform bound after it;
- a third lambda that captures the cell outside the struct.

No fixture's emitted C changes otherwise, and no turmeric-spices file does.

**A `^mut` cell shared by a struct's lambdas, 2026-11-30 (later again).** A
counter's cell leaked:

```turmeric
(defn make-counter [start : int] : Counter
  (let [^mut n start]
    (Counter (fn [] : int (do (set! n (+ n 1)) n))
             (fn [] : int n))))
```

The struct owns both lambdas and its caller frees them. But a cell can be
owned only by the env of the lambda the `let` returns, and here no single
lambda is the result, so the cell (8 B) was never freed. A struct's
closure fields are released together, though: one `drop_fnfields_<T>` by
whichever binder owns the struct. None is released alone, because a field
read out is an alias of the struct, not an owner, and `set!` of a field
drops nothing. So the first capturing lambda's env owns the cell for all of
them, and the others' envs never touch it when they go
(`fnfield_decide_cell_share`, `src/compiler/elab_forms.c`).

That holds when:
- every capturer of the cell is a lambda written directly as an argument of
  the constructor the `let` returns, in a boxed closure field;
- the cell is named nowhere else in the `let`;
- the constructor's other arguments are pure, so a multi-shot resume cannot
  build two structs around one cell;
- each capturer passes what one owning lambda would
  (`closure_capture_can_be_owned`).

A single capturing lambda in a struct is covered too.

`tests/fixtures/mut-cell-shared-by-struct-lambdas` and `-cps` pin it
(leak-checked; 840 B in 105 allocations and 16 B in 2 on the previous
commit). The first covers a counter, a three-field struct, a single
capturer, a `^copy` copy, a field read out and called, and 100 counters in
a loop. `-kept` (known-leak) holds what still leaks: a closure field read
out and returned, a struct whose field was replaced with `set!` (which drops
nothing, so the struct is no owner), and a struct built around a call that
is not proven pure.

No other fixture's emitted C changes, and no turmeric-spices file does.

Found on the way, both reproducing on `main`:
- [set-closure-field-stores-bare-fn](../archive/set-closure-field-stores-bare-fn.md):
  storing a capture-free lambda or a named defn into a boxed closure field
  with `set!` stored the bare C function, and calling the field crashed.
  Fixed the same day;
- [closure-field-read-as-let-tail-assigns-int-to-void-ptr](../archive/closure-field-read-as-let-tail-assigns-int-to-void-ptr.md),
  a C warning that kept `(let [c ...] (.inc c))` out of a fixture. Fixed the
  same day.

**A call that hands back one of its arguments, 2026-11-30 (later again).**
`(Holder (pick f g c) 1)` with `pick`'s body `(if c a b)` leaked both
lambdas even when the struct stayed in its `let`. The escape walk now treats
such a call's value as another name for each argument it may hand back
(`call_hands_back_mask`, `src/compiler/emit_core.c`). Those are the
type-variable parameters the body names only as a bare value in a tail
position: the body itself, a `do`'s last item, a branch of an `if`, a
`let`'s body, a `match` arm. Any other mention drops the parameter: an
argument, an init, a capture, a `set!`. The callee keeps none of them, and
wherever the call's value goes, each may have gone. That covers a struct
built around the call, a call head `((pick f g c) 3)`, and a `let` bound to
it. Other work in the body (`(do (println 1) x)`) does not matter to the
alias.

Only the escape walk reads it. Ownership still needs `call_hands_back_arg`:
which argument came back is unknown, and the callee may perform. So a
struct around such a call owns neither lambda, and when the struct leaves,
both leak.

`tests/fixtures/closure-handed-back-by-either-argument` (leak-checked; 312
B in 13 allocations on the previous commit) and `-cps` (a multi-shot
handler; 96 B in 4) pin it. `-kept` (known-leak) holds what is not freed: a
struct that leaves holding one of two lambdas, and a callee that binds its
parameter to a local first. As on any call the walk looks through, the
other arguments must be names or literals. A `perform` written among them
is not looked through, so the fixture binds it first. No fixture's emitted
C changes otherwise, and no turmeric-spices file does.

**A move past a pure call, 2026-11-30 (later again).** The move into the
next binding's struct needs nothing between the two to be able to perform:
a multi-shot resume would build two structs around one lambda, a double
free. That used to mean the constructor's other arguments were names,
literals or lambdas, so `(Holder cap (side))` and `(Holder cap (+ k 1))`
leaked. An argument proven pure is accepted now. The purity walk the
refinement checker already had (`rt_expr_is_pure`, `src/compiler/elab_fns.c`)
proves it: arithmetic, an `if`, a call of a function that computes a value
and touches nothing. A `perform` there is impure, and a form the walk does
not model reads as not pure.

A call that prints, or any inline C, stays refused. Inline C cannot perform,
but `call/cc` is inline C, and re-entering a continuation captured in that
argument would rebuild the struct. An indirect call stays refused too: it
could reach a `perform`.

In a unit that declares an effect, a constructor argument holding a call is
hoisted into a `let` first (effect-row-lost-through-a-constructor-argument),
and that hid the lambda from the move. A proven-pure argument cannot
perform, so a constructor's is no longer hoisted
(`elab_hoist_control_operands`, `src/compiler/elab_call.c`). The purity walk
is asked only of constructor arguments.

`tests/fixtures/closure-moved-past-pure-call` and `-cps` pin it
(leak-checked; 72 B in 3 and 96 B in 4 allocations on the previous commit).
`closure-move-refused`'s `called` now passes a call that prints, and `via`
passes an indirect one; both are still refused. One other fixture emits
different C: `cps-match-carrier-sum-struct-payload`'s `(PO (mk-str) 7 1)`
no longer binds `(mk-str)`, which is `(:: 0 Str)`, to a hoist temp. No
turmeric-spices file changes.

**A moved lambda that is also called, 2026-11-30 (later still).** The move
into the next binding's struct required the lambda to be named nowhere else
in its `let`. A direct call `(cap x)` after the struct is built is allowed
now (`fnfield_decide_move`, `src/compiler/elab_forms.c`). It reaches the env
the struct holds, as `((.run h) x)` would, and keeps nothing.

The call must not run after the struct's closures are freed. The `let`'s own
frees come after its body, and a binding of the same `let` that takes the
struct over encloses everything after it. A `let` NESTED in the scope can
free them earlier: a let-bound move of a move-only struct owns it, and so
does a call-head temp such as `((.run (keep h)) 1)`. After that `h` cannot
be named again, but `cap` can still be called, which is a use-after-free.
So a lambda that is called is moved only when no nested `let` binds anything
from the struct.

`tests/fixtures/closure-moved-and-called` pins the freed shapes
(leak-checked; 96 B in 4 allocations on the previous commit): a call before
the struct leaves, in a later binding, in a nested `let` that binds nothing
of the struct, in a loop, and through a `^copy` struct.
`closure-moved-and-called-cps` does the same in a `let` that performs (144 B
in 6). `closure-move-refused` swaps its old "used again" shape, now freed,
for the nested-`let` one (`rebound`), still refused. With the refusal
switched off, `rebound` is a heap-use-after-free under the leak-check build.
No other fixture's emitted C changes, and no turmeric-spices file does.

**The CPS half, 2026-11-30 (the same day, later).** A struct that owns its
closure leaked on the CPS path whenever its `let` performed. The free
(`Binding.drops_fn_fields`) is decided by the strict escape walk, where a
`perform` is an escape. That is right for the direct emitter's scope-end
free: a multi-shot resume could re-run the body after it. The CPS backend
frees through the entry boundary's reap list instead (`emit_fnfield_reap`),
after every resume the entry sees, as it already did for a closure
(`cps_closure_env_freeable`). So a second answer,
`Binding.drops_fn_fields_reaped`, is decided with a `perform` not an escape
(`fnfield_struct_escapes_reaped`), and only the CPS reap reads it. A
perform's arguments are still walked, so a struct handed to `perform` stays
kept.

What this frees:

- a struct built before a multi-shot perform: freed once, after both
  resumes;
- a struct built after a perform: each resume builds and frees its own;
- a struct from a fresh call;
- a struct in a function that handles its own effect;
- one struct per turn of a performing loop.

A `let` bound to a deep `handle` also owns a struct when the handled body
and every clause produce a fresh one (`fnfield_clause_fresh`,
`src/compiler/elab_forms.c`). A clause's `(resume k v)` of its own `k` is the
value the resumed body goes on to produce. The handle's continuation now
registers that local's closures as it reads the value out of its slot, as a
heap join's local does (`emit_handle`, `src/compiler/emit_cps_ir.c`). A
shallow handler, and a clause handing back anything else (a global's
struct), are not followed. A move-only struct live across a perform answered
by a `^multishot` handler is already refused by the type checker
(TUR-E0500), so a handle cannot deliver one struct twice.

`tests/fixtures/closure-owner-struct-cps-reaped` pins it (leak-checked; 1656
B in 69 allocations on the previous commit). Each handle sits in its own
function, so its reap runs when that function returns. A struct a handler
keeps is called through after that, and is not freed. No other fixture's
emitted C and no turmeric-spices file changes.

The same fixture pins the fix for
[effect-unit-field-read-hoist-leaks-returned-struct](../archive/effect-unit-field-read-hoist-leaks-returned-struct.md),
filed and fixed the same day. In a unit with an effect, `((.run (mk 2)) 5)`
arrived at the call-head path with its receiver already bound out by a
`let` that ended before the call. That binding now moves out around the
call and owns the receiver (`elab_call_head_expr`,
`src/compiler/elab_call.c`).

**Narrowed again 2026-11-30: a closure a generic call hands back.**
`(Holder (ident f) 1)` puts `f` in the struct exactly as `(Holder f 1)`
does when `ident`'s body IS its type-variable parameter --
`(defn ident [T] [x : T] : T x)`. The call's value is then the very word
passed: no box is minted, and the callee keeps nothing and evaluates nothing
else (`call_hands_back_arg`, `src/compiler/emit_core.c`). Each place that
asks where a closure went now looks through such a call:

- the escape walk (`esc_alias_names_b`; a `let` bound to the call is an
  alias);
- the struct's "did it mint this closure" check (`fnfield_closure_is_fresh`);
- the move into the next binding's struct (`fnfield_decide_move`);
- a `let`'s own free of `(let [g (ident (fn ...))] ...)`;
- a factory whose tail is `(ident (fn ...))`.

So the closure is freed by its own `let` when the struct stays in scope, by
the struct when the lambda is written at the call or moved in, and by the
caller of such a factory.

In a unit that declares an effect, a constructor argument holding a call is
hoisted into a `let` first (effect-row-lost-through-a-constructor-argument),
and that hid the struct from all of the above. A hand-back call cannot
perform, so it is no longer hoisted (`saffron_operand_has_call`,
`src/compiler/elab_call.c`).

`tests/fixtures/closure-handed-back-by-generic-call` pins it (leak-checked;
2136 B in 89 allocations on the previous commit, including a multi-shot
perform on the CPS path). It also checks that the closure is kept when a
second argument stores it or a copy of the struct goes to a global.
`fn-param-through-type-variable-slot` and `fn-value-matrix-ok-rows` leak 48
and 24 B less: a fn parameter only ever called through `((ident d) 10)` is
non-retaining now, so the caller frees what it passed.

Still not followed:

- for ownership, a callee that does more than hand its argument back:
  `(if c x y)` may hand back either one, and `(do (log x) x)` evaluates
  something else (the escape walk follows both shapes since later the same
  day, above). A concrete `(fn ...)` parameter may be re-packed into a box;
- a callee whose body is not elaborated yet when the caller is (mutual
  recursion), which answers no.

On the CPS path, a struct that owns its lambda or has one moved in leaked
the same 24 B without the call. That is fixed by the CPS half above.

Found on the way:
[effect-unit-field-read-hoist-leaks-returned-struct](../archive/effect-unit-field-read-hoist-leaks-returned-struct.md),
since fixed (above).

Checked against the previous commit:

- Fixtures: 17 emit different C. Two are the sixteenth async narrowing's and
  one is the new fixture. Ten differ only in `#line` paths (main's checkout
  is elsewhere).
- `cps-byvalue-struct-closure-field-value` renames a temp: a hoist it no
  longer makes.
- `fn-value-at-tyvar-slot-static-box` now drops its struct's fn fields. The
  box is static, so the drop is a no-op, and the fixture is leak-clean before
  and after.
- `fn-param-through-type-variable-slot` and `fn-value-matrix-ok-rows` free
  one more env each (above).
- turmeric-spices (`880604a`, 823 files that emit): none changes.

**Narrowed 2026-11-30: a callee that spawns its parameter as a settled body
keeps nothing.** The `spawn-it` shape below is freed by the caller when the
thunk `(async f)` elaborates to is a body the CPS backend does not emit. Such
a body runs inline and has settled by the time the spawn returns, so the spawn
is a call of `f`. The elaborator's mask could not say so: it is inferred
before the backend chooses, and a thunk the backend DOES emit can park (a
rank-2 awaiter). Emission re-asks it
(`emit_param_spawn_settled_nonretain`, `src/compiler/emit_core.c`). A lambda
written at the call is dropped after the call, and a let-bound one at its
let's exit. Pinned by `tests/fixtures/async-settled-lambda-spawn-freed`
(leak-checked). Still kept, by
[async-capturing-body-env-never-freed](async-capturing-body-env-never-freed.md)'s
rules, and pinned by `async-fn-param-spawn-held` (still a known leak): a
lambda that may await, a result that may view a Drop capture, a `^fat`
parameter (its body cannot be named, so the callee cannot know it settles),
and a let the CPS backend lowers. Fix direction 5 is still what those need.

**A closure a callee keeps, 2026-11-29.** The same hole seen from a call: a
lambda handed to a function that KEEPS its `(fn ...)` parameter past the call.
Found executing
[async-capturing-body-env-never-freed](async-capturing-body-env-never-freed.md),
whose last open call shape it is: `(defn spawn-it [f : (fn [] int)] :
ptr<void> (async f))` spawns the parameter without awaiting it, so the
spawned body may still be running when `spawn-it` returns. The caller cannot
free the env it passed (24 B a call, unbounded in a loop) and the callee did
not mint it. The awaited twin, `(await (async f))`, has settled by the time
the callee returns and is freed by the caller since the same day
(`async-fn-param-spawn-awaited`). Pinned by
`tests/fixtures/async-fn-param-spawn-held` (leak-checked as a known leak).
Fix direction 5 below is the design this needs; it is not started.

**A global's initial value, 2026-11-29.** `(def ^mut kept : C (C zero 0))`
boxed `zero` for the fn field with a malloc in module init, and the first
`set!` of `kept` orphaned it: 24 B per global, the last leak in
`tests/fixtures/fnfield-owner-struct-copy-kept`. The constructor spine that
IS a `def`'s value -- that ctor call and ctor calls nested as its arguments --
is never dropped, so its fn-field shims of a named defn opt into the shared
static `{ shim, fn }` box (`elab_def_init_static_fn_fields`,
`src/compiler/elab_fns.c`), as a `^fat` argument slot already does. It is
handed out opaque, with the box's no-op header, so a copy that a drop later
reaches is released harmlessly. `global-init-fn-field-static-box`
(leak-checked; 48 B on the previous commit) pins it, and
`fnfield-owner-struct-copy-kept` runs clean and lost its `known-leak` marker.
A nested struct field's own box, which a nested ctor needs when the inner
struct owns a closure, is a different leak:
[closure-struct-field-boxed-reads-as-int](closure-struct-field-boxed-reads-as-int.md).

**Narrowed 2026-11-28.** Repro 1 is fixed: a `let`-bound lambda whose only
destination is the struct the next binding builds is moved into it
(`Binding.fnfield_moved_into`). The struct then owns it, as it would a lambda
written at that argument, and frees it at the end of its last owner's `let`.
`tests/fixtures/closure-moved-into-struct` (leak-checked) pins it, and
`closure-in-escaping-struct-kept` went from 80 to 56 B leaked (on `main` that
fixture is a use-after-free).

**Factories, 2026-11-28.** A function whose tail is a lambda
(`returns_fresh_closure`) hands its caller a fresh env, and the caller frees
it. That used to require scalar captures and a scalar result. Now it is
enough that the env's drop glue frees only the box
(`closure_env_drop_frees_box_only`) and that an ADT, applied or `cstr` result
cannot point into it. A factory capturing a `^mut` cell, a closure, a struct
or a handle -- the spices' `count-then-stop` and `sax-transform-handler` --
is freed by its caller.

- Nine fixtures leak less and two go clean: `fat-box-ascribed-aggregate-return`
  and `poly-combinator-application-element-inference`, which carry
  `requires.leak-check` now. `fresh-closure-nonscalar-captures` pins the rule.
- The `xml`, `html`, `dom-core` and `signal` shards pass. Under
  `TUR_SANITIZE_PROGRAMS=1` there is no memory-safety error, and leaks went
  down 896 B in `xml`, about 55 KB in `html` and 160 B in `dom-core`.
- What the env captured is still not freed: a `^mut` cell, a lambda the
  factory built, a struct's closures. That is "Let a lambda's env own...",
  below.

**Env ownership, 2026-11-28.** The env of a lambda can now OWN a capture
(`Closure.owned_capture_mask`), and its drop glue frees it: `TUR_CLOSURE_DROP`
for a lambda, each closure field for a struct. The capture must be a lambda
or a closure-owning struct, bound right before the lambda -- the next
binding, or the `let`'s result -- and named nowhere else. Its own `let` must
not be freeing it anyway, and the lambda's uses of it must keep it in; the
lambda's result must not be able to reach it.

Repro 3, an owner struct captured by a returned lambda, and a closure a
factory built (`twice-of`'s `step`) are freed now
(`closure-env-owns-capture`, leak-checked). `closure-in-escaping-struct-kept`
runs clean and lost its `known-leak` marker. `closure-env-owns-capture-refused`
(known-leak) pins the refusals: the lambda hands the capture back, stores it,
hands back the struct, or shares it with a second lambda.

Excluded: `letrec` members and lambdas that capture a sibling -- two
mutually capturing members would each own the other.

**`^mut` cells, the same day.** A `^mut` captured by the lambda a `let`
returns -- `(let [^mut seen 0] (fn ...))`, turmeric-spices' `count-then-stop`
and `signal`'s `cycle` -- is a third kind of owned capture. The returned
lambda takes the cell out of the `let`, so the `let`'s own free
(`let_binding_mut_cell_freeable`, switched off by `owned_by_capture`) could
never fire. The glue frees the cell as that free would. It is refused when a
lambda, nested defn or defer inside captures the cell again.

`closure-env-owns-mut-cell` pins it, `closure-captured-mut-shared`'s
`make-counter` goes leak-clean (now leak-checked), and the refusal joined
`closure-env-owns-capture-refused`. The "result may reach the capture" check
now applies only to a non-scalar result, as in
`closure_env_drop_ok_under_scalar_result`: a scalar result is copied out.
That let `summer`'s cell, and a scalar-result lambda's other captures, be
owned.

**A bug caught on the way:** `Closure` comes from arena memory that is not
zeroed. The first build of this read garbage mask bits from three allocation
sites, which turned a leak-checked fixture into a use-after-free. Each site
now initialises it.

The move is refused, and the lambda still leaks, when:

- the lambda is used again, other than by a direct call (a call is allowed
  since 2026-11-30, unless a nested `let` may take the struct over first:
  above);
- another closure field of the struct is borrowed, since the struct would
  then free that one too (moved since 2026-11-30: the struct owns just the
  moved lambda's field, above);
- something evaluated between the two could perform, since a multi-shot
  resume would build two structs around one lambda (a call proven pure is
  accepted since 2026-11-30: above).

`tests/fixtures/closure-move-refused` pins those (known-leak); a wrong move
there is a double free.

**Still open after all of the above** (as written on 2026-11-28 and amended
since; the current list is "What remains" at the top):
- repro 2, a closure kept in a global or a vec;
- `closure-slot-ptr-void-param-sinks`'s closure, pushed into a vec and stored
  in a struct;
- a generic call's result that leaves the `let`, when the callee does more
  than hand its argument back: nothing owns it (since 2026-11-30, a callee
  that does only that is followed, and one that hands back one of its
  arguments is an alias for the escape walk);
- an owner struct whose copy is kept in a global, when that global is then
  overwritten (the copy is reachable until then; a global's initial value is
  no longer a leak, above);
- the refused moves and captures (a lambda only called again is moved
  since 2026-11-30, and one whose constructor is further down, nested, or a
  constructor function's: above). A lambda named once per branch of an `if`
  is still refused;
- a lambda handed to a constructor function that is not proven to return
  once (it calls inline C, or calls a function not proven to), or that
  holds it on one path only (`closure-arg-owned-by-result-struct-kept`);
- a `^mut` cell shared by two lambdas in one `let` -- except lambdas that
  end up in the struct the `let` returns (written there, or bound and moved
  in), which share it since 2026-11-30. A cell with ONE capturing lambda is
  owned by that lambda's env wherever it goes (2026-11-30, above), unless
  the `let` also names the cell, or the lambda is built in a loop or on one
  branch;
- a lambda handed to a function that keeps its parameter past the call --
  spawns it without awaiting it as a body that can park, or under a result
  that may view a capture (`async-fn-param-spawn-held`; a settled spawn is
  freed since 2026-11-30), or stores it in a global or a vec (repro 2 from
  the callee's side; a callee that stores it in the struct it returns hands
  it to that struct since 2026-11-30, above).

**Checked for the move:** every fixture's closure frees, emitted against the
previous commit, changed only in `closure-in-escaping-struct-kept`.
turmeric-spices `24d2bbd` (782 files that emit) changed in one free, in
`xml/tests/sax_errors.tur`. `count-starts`' handler lambda is freed now: the
parser's `__deliver-chunk` only calls it, through a thunk it hands to
`with-region`, which the escape walk follows since the same day's
fnfield-owner-struct-copy-outlives-scope fix. The `xml` shard passes, and its
tests under `TUR_SANITIZE_PROGRAMS=1` show the same 8 leak reports as on
`main` and no memory-safety error. One of those reports is 24 B smaller.

**Severity: low-medium (leak, one closure env per construction, 24 B in the
repros).** A `let`-bound capturing closure that ends up somewhere outliving the
`let` -- a struct handed out of the scope, a global, a lambda that is returned,
a vec -- has no owner. Its `let` cannot free it, since that would be a
use-after-free. Whatever now holds it did not mint it, so does not free it
either (`Binding.fnfield_owner`, the env drop glue).

What is left after
[fnfield-ctor-param-closure-leaks-in-caller](../archive/fnfield-ctor-param-closure-leaks-in-caller.md)
(2026-11-28), which made a closure stored in a struct that STAYS in its scope
free at the end of its `let`.

## Repros

`tests/fixtures/closure-in-escaping-struct-kept` carries the first three.
Each closure is called after its `let` has ended, so the leak-check gate
fails on a use-after-free there. It runs clean since 2026-11-28 (repro 2's
closure is reachable through the global; see the notes above).

```turmeric
(defstruct Holder [run : (fn [int] int)  tag : int])
(defn keep [h : Holder] : Holder h)

;; 1. the struct leaves through a function that returns it
(defn leak-out [k : int] : Holder
  (let [cap (fn [x : int] : int (+ x k))
        h   (Holder cap 1)]
    (keep h)))

;; 2. its closure field is stored in a global (or pushed into a vec)
;; 3. the struct is captured by a lambda that is returned
(defn capture-out [k : int] : (fn [int] int)
  (let [cap (fn [x : int] : int (- x k))
        h   (Holder cap 3)]
    (fn [x : int] : int ((.run h) x))))
```

```turmeric
;; 4. the callee keeps its parameter: the spawned body may outlive the call
;;    (it may await, so the thunk `(async f)` builds is one the CPS backend
;;    emits; a lambda that cannot await is freed since 2026-11-30)
(defn spawn-it [f : (fn [] int)] : ptr<void> (async f))
(defn held [k : int] : ptr<void>
  (spawn-it (fn [] : int (if (< k 0) (next-value) (+ k 1)))))
```

Two more shapes:

- **A closure pushed into a vec and stored in a struct.**
  `tests/fixtures/closure-slot-ptr-void-param-sinks` does this with `cap`
  (24 B). `main` freed it through the struct with nothing proving the struct
  was its last holder; since fnfield-struct-binder-frees-borrowed-closure it
  leaks.
- **A closure a generic call hands back**, `(Holder (pick f g c))`. The
  struct does not know whether `pick` returned its argument or something
  new, so it owns neither. (Since 2026-11-30, a callee whose body is its
  parameter, `ident`, is followed. So is, for the escape walk, one that
  hands back one of its arguments: a struct that stays in its `let` lets
  both lambdas be freed by their own `let`s.)

A constructor function whose body contains inline C (which can keep its
closure parameter by its C name) is not trusted either. A closure passed to
one is not freed by the caller.

**An owner struct's copy that outlives its `let`.** The struct minted its
closure, so it is the owner. A copy outlives the `let`: captured by a returned
lambda, kept in a global, or handed to a function that keeps it. On `main`
that freed the closure under the copy, a use-after-free:
[fnfield-owner-struct-copy-outlives-scope](../archive/fnfield-owner-struct-copy-outlives-scope.md).
It leaks now -- or, for a copy kept in a global, is reachable until the
global is overwritten. `tests/fixtures/fnfield-owner-struct-copy-kept` pins
those shapes (leak-clean since 2026-11-29, when its last leak, the globals'
overwritten initial values, went away).

## Root cause

Ownership of a closure env is a property of the binder that minted it: a `let`
frees what it bound when the escape walk (`closure_binding_escapes`,
`src/compiler/emit_core.c`) proves nothing else still holds it. A struct
frees only closures its own init minted. There is no move of a closure from
its `let` into whatever it escapes to.

## Fix directions

1. ~~**Move a closure into the struct that takes it.**~~ Done for the
   adjacent-binding shape and, since 2026-11-30, for the struct the `let`
   returns and for a constructor anywhere the lambda's one mention is
   evaluated exactly once (`fnfield_decide_far_move`, above). Other
   arguments that are calls are accepted when proven pure (2026-11-30,
   `rt_expr_is_pure`). Left: a constructor per branch of an `if` or `match`
   (each branch would need its own destination, and a branch that builds
   none would leak). A "cannot perform" walk weaker than purity would also
   let a call that prints through. It would have to keep inline C out,
   since `call/cc` is inline C.
2. ~~**Let a lambda's env own a struct it captures.**~~ Done (above) for a
   capture bound right before the lambda. A `^mut` cell is owned by the
   returned lambda that captures it, or, since 2026-11-30, by the first of
   the lambdas in the returned struct that capture it, or by its one
   capturing lambda wherever that goes. Any other cell's owner is the cell
   machinery (mut-cell-is-never-freed), which frees a cell only when every
   capturing lambda dies in its scope. Two lambdas that live apart -- one
   returned, one stored -- would need a counted cell.
3. A closure stored in a vec or a global (repro 2) needs the container to
   own its elements, which is a container-ownership question, not this one.
   Planned: [owned-containers-plan](../upcoming/owned-containers-plan.md).
4. A generic call's result (`(Holder (ident f))`): done (2026-11-30) for a
   callee whose body IS the type-variable parameter (`call_hands_back_arg`).
   A callee that may hand back either of two arguments (`(if c x y)`), or
   evaluates something else first (`(do (log 1) x)`), is an alias of each
   in the escape walk since the same day (`call_hands_back_mask`); the
   struct is then the owner of neither. For ownership through
   `(do (log 1) x)`, a move or a fresh lambda would also need "nothing else
   it evaluates can perform" (the purity walk the move now uses could
   answer it). `resalias_fnfield_param_mask` answers the alias question for
   a struct argument.
5. **A parameter the callee CONSUMES** (repro 4; not started). Today a
   fn-typed parameter is either non-retaining
   (`Binding.nonretain_param_mask`: the caller frees what it passed once the
   call returns) or retained, and a retained argument has no owner. A third
   answer, "the callee takes it over", would give it one: the thunk
   `(async f)` elaborates to would own `f`'s env and drop it when the spawned
   body settles, and a callee that stores `f` in a struct it returns would
   make that struct the owner.

   What it takes, and where it can go wrong:

   - **A per-function consume mask**, inferred like the non-retaining one: a
     greatest fixed point over self-calls, resolved at the end of
     elaboration for a caller above its callee and for mutual recursion (the
     pending lists `elab_nonretain_resolve_forward` and
     `elab_adt_mask_resolve_forward` already keep), and read by both the
     direct and the CPS call paths. A parameter is consumed only when EVERY
     path through the body hands it to exactly one owner; a branch that
     drops it on the floor must then drop it itself.
   - **The callee cannot tell what it was handed.** A `(fn [] T)` parameter
     is a `tur_poly_fn_t` (`{ env, fn, fn_cps }` by value), a `^fat` one a
     box. Either may be a fresh lambda, a named function (no env, or a
     static box), or a closure the caller goes on using
     (`async-fn-param-spawn-held`'s `named`). So the CALLER must make the
     argument safe to drop: move a lambda written at the call or a local
     whose last use this is, and for anything else pass something whose drop
     is harmless -- a static box's keep header already is; a closure still
     in use would need a counted box (the shared env
     async-capturing-body-env-never-freed built, `Closure.emit_state`) or a
     copy. A mismatch in either direction is a double free or a
     use-after-free, in ordinary higher-order code, not only async code.
   - **Indirect calls.** A consuming function passed as a VALUE is called
     by someone who cannot see the mask. Either the convention is part of
     the fn type (as `^fat` is not, which is how
     [async-of-fat-fn-param-jumps-into-the-box](../archive/async-of-fat-fn-param-jumps-into-the-box.md)
     happened), or a function taken as a value gets a non-consuming wrapper
     that keeps today's behaviour (leak, never a double free).
   - **A decision made before either side is emitted.** The counted box of
     async-capturing-body-env-never-freed first kept its flag on a `Closure`
     the CPS mark pass had cloned, and a spawn retained a count that was
     never allocated. Whatever marks a call "moves its argument" must be
     decided at elaboration, on records both the caller's and the callee's
     emission read.

   A narrower first step that needs none of the indirect-call work: consume
   only for a `defn` that is never taken as a value, called directly with a
   lambda written at the call. (`spawn-it`'s `held` and `named`, the shapes
   this was first written for, are freed without it since 2026-11-30: their
   thunk settles. What still needs it is a spawn that can park or whose
   result may view a capture -- `async-fn-param-spawn-held`.)

   **Done from the caller's side, 2026-11-30, for a callee that stores the
   parameter in the struct it returns** (above). It needs no consume mask
   and no convention: the callee is compiled as before, an indirect call of
   it is the leak it was, and the caller decides alone, after the call,
   with a run-time check that the result holds the env. That works because
   the new owner is the call's own result. A callee that keeps the
   parameter anywhere else (a spawned body, a global, a vec) has no result
   to hand it to, and still needs the mask above.
