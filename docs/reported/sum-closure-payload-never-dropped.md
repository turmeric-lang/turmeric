# A capturing closure held in a by-value Option/Result local is released only in its simplest shapes

**Narrowed 2026-12-05 (argument):** a fresh sum of closures handed straight
to a call that only reads it, `(tag (mk 3))` or `(tag (B (fn ..)))`, is
dropped after the call, as `(let [t (mk 3)] (tag t))` already was. Each such
argument of a statically dispatched call with a scalar result is bound to a
temp of its own (`elab_call_bind_csum_args`, `src/compiler/elab_call.c`), and
the temp's `let` asks the callee whether it keeps the payload, so a callee
that keeps it leaves it alone. Only where the order of evaluation stays (every
argument before the last one bound is bound too or names no call), and not
for a tail or self call. 24 B per call before, 0 now; fixture
`sum-closure-payload-arg-to-reader-freed` (leak-checked: a `^borrow` reader,
a by-value one, a constructor written there, a second argument, 50 turns).

**Narrowed 2026-12-06:** a `(Result int (fn [int] int))` built by the
constructor functions, `(if c (ok n) (err (fn ..)))`, is dropped too: a
wrapper call over a plain payload (`(ok n)`) read as not fresh in
`sum_tail_builds_fresh_closure`, where the constructor itself, `(Ok n)`, was
fine. A match binder that cannot hold the closure -- a `cstr`, or a stdlib
container of plain values, read by `vec-len` -- is no escape of it any more
(`scp_type_holds_no_closure`), so `(Result (Vec int) (fn [int] int))` drops
its closure as well (its container is the owned pass's:
[mixed-container-closure-sum-local-partly-leaks](mixed-container-closure-sum-local-partly-leaks.md)).
Fixture `result-closure-local-dropped` (leak-checked; 96 B before, 0 now).

**Narrowed 2026-12-05:** a non-generic `defdata` of closures, `(On (fn [int]
int)) (Off)`, is dropped as an Option is (the drop walk read only type
applications, so `(let [o (On (fn ...))] ...)` leaked), and so is a sum built
over a closure local of the same `let`, `(let [f (fn ...) o (Some f)] ...)`,
when no other binding or the body lets `f` out. A constructor matched in place,
`(match (On (fn ...)) ...)`, is bound to a hidden `let` as a call's sum is
(`elab_hoist_closure_sum_scrutinee`), and a named function as the payload,
`(On inc1)`, has its `{ shim, fn }` box freed the same way
(`sum_payload_fn_box`; 24 B per construction before). The caller's side -- a
sum a function returns -- is
[returned-sum-closure-payload-never-dropped](../archive/returned-sum-closure-payload-never-dropped.md),
resolved the same day; `tests/fixtures/sum-closure-payload-fresh-call-dropped`
pins all three.

**Narrowed 2026-11-07: item 4's non-scalar-result half.** A closure whose
glue releases a Drop-instance capture is dropped with a `cstr` (or any
non-scalar) result too, when nothing its body can return was reached from a
capture: every tail value -- through `if` branches, `do` / `let` bodies and
`match` arms -- is a literal, one of the closure's own parameters, or a call
whose whole subtree names no capture (`closure_result_may_view_capture`,
`src/compiler/emit_core.c`, asked by `closure_env_drop_ok_under_scalar_result`
for a non-scalar result). A capture itself, a let-bound local or a match
binder in tail position (either may alias a capture), or a constructor keeps
the old answer. Pinned by
`tests/fixtures/sum-closure-payload-nonscalar-result-dropped` (leak-checked:
literal branches, a returned parameter, a capture-free call, a match on a
parameter, 50 turns of each; 24 B and one `Res` per call before, 0 now). Left
of item 4: inline C naming a capture. Found on the way and fixed:
[closure-option-param-forward-decl-disagrees](../archive/closure-option-param-forward-decl-disagrees.md)
-- a capturing lambda with an `(Option int)` parameter did not build at all.

**Narrowed 2026-11-06: item 4's scalar-result half.** A closure whose glue
releases a Drop-instance or owned `^fat` capture is dropped too when its
result is a plain scalar; see item 4.

**Severity: low-medium (24 B per construction, in ordinary programs).**
`(let [cb (some (fn [x] (+ x k)))] ...)` mallocs the closure's env and hands
it to the sum. Before 2026-10-08 nothing released it at scope exit, unlike
the same closure let-bound on its own (`TUR_CLOSURE_DROP` at the let's end) or
stored in a by-value struct's fn field (`drop_fnfields_<T>`). An optional
callback built per call leaked its env every call.

**Narrowed 2026-10-08: the direct shapes are fixed** (`emit_expr.c`,
`let_binding_sum_closure_freeable`). Such a local now drops its live arm's
closure at scope exit, through the closure's own header drop, when it provably
holds the env's only reference:

- the init wraps a fresh capturing closure literal whose env drop is shallow
  (`closure_env_drop_is_shallow`: scalar captures, no inline C) directly in a
  one-field constructor (`(Some <closure>)`, `(Ok <closure>)`), or through a
  function whose whole body is that constructor over its one parameter
  (stdlib `some` / `ok` / `err` -- asked structurally, so a user function
  named `some` that keeps its argument is not trusted);
- every use of the local is a `match` whose non-scalar arm binders are only
  invoked (`closure_binding_escapes`), an argument to a tag predicate whose
  whole body is a `match` returning literals (`some?` / `none?` / `ok?` /
  `err?`), or an argument to a statically known callee whose body does the
  same with its parameter (`fn_param_keeps_no_payload_closure`, memoized per
  FnDef, recursion read as "keeps"; the callee must have no inline C and a
  runtime-pure row with no `await`, so a continuation captured inside it
  cannot call the closure after the caller's `let` has freed it). Option's
  `ap` instance qualifies, and so do user helpers that match and call.
- the payload closure itself cannot suspend either (same test).

It works on both the trailing-drop path (`emit_let_value`) and the tail path
(`let_binding_push_scope_frees`), where the call's value is put in a temp
before the drop runs.

Pinned by `tests/fixtures/sum-closure-payload-dropped` (`requires.leak-check`:
`(some ...)`, `(Some ...)` written directly, an `Ok` arm next to a returned
`Err` int, `some?` then `match`, and 1000 constructions from a `while`) and
`tests/fixtures/sum-closure-payload-kept` (shapes that must keep the closure,
because something else can still reach it: returned, an arm returning it,
callees that store it, return the Option, recurse, or are inline C, and an
alias).

## Measured

`(defn run [k] (let [bump k ff (some (fn [x] (+ x bump)))] (match ff (Some f)
(f 41) (None) 0)))`, under ASan: 24 B leaked per call before, 0 now.

One shape was a use-after-free during development and is the reason for the
structural predicate check. `keep-opt` matches the closure out and
`vec-push!`es it, returning an `int`, yet its inferred
`nonretain_sum_param_mask` bit is set. That mask is about keeping the sum's
BOX (the RM1 / value-struct drops it serves free the box, not a closure
inside it), so it says nothing about a closure taken out of an arm.
`sum-closure-payload-kept`'s `kept-by-callee` pins it: it segfaults without
ASan if the drop ever trusts that mask again.

## What is left

Each of these still leaks the env, as before. None is freed early.

1. ~~**A dictionary-dispatched callee inside a generic.**~~ **Fixed
   2026-10-12.** The call's `fn_binding` names a representative instance,
   not the one that runs, so only a statically dispatched call was asked.
   The payload walk (`sum_closure_payload_escapes`, `src/compiler/emit_expr.c`)
   now re-resolves such a call under the active spec
   (`emit_reresolve_method_fndef`, as the call itself is emitted) and asks
   the instance method that runs; inside a callee's own memoized question it
   does not (the active spec is the caller's there), so that answer stays
   conservative. 2400 B in 100 calls before, 0 now. Pinned by
   `sum-closure-payload-dict-dispatch` (leak-checked) and
   `sum-closure-payload-dict-dispatch-kept` (one instance keeps the closure
   in a global vector; called after the generic returned). Found on the way,
   pre-existing on `main`: that program did not LINK -- its two instances
   are `defopaque :int`, so the generic's specs are Gap H siblings with one
   C signature, and a CPS-emitted caller's cps->direct call tied between them
   and fell back to the never-emitted base (`find_mono_clone_for_call`,
   `src/compiler/emit_cps_ir.c`, now breaks the tie with the clone the
   emitter recorded for that call). (Before 2026-10-08 this item also
   covered every statically known callee; a first version of this report
   pointed at the `:int`-reader rows of carrier-sum-option-boxes-have-no-owner
   as this shape. They are not: those fixtures erase the closure to `int`
   themselves.)
2. ~~**`unwrap` / `unwrap-or`**: the read hands the closure out as a value.~~
   **Fixed 2026-10-12.** A callee that only PROJECTS the payload keeps nothing
   (`fn_projects_payload_of`, `src/compiler/emit_expr.c`). Its whole body is a
   `match` on that parameter. Each arm answers either its own binder or
   something that names neither the parameter nor any binder. The callee
   cannot suspend, and its inline C never spells the parameter's name.
   `unwrap`, `unwrap-or` and `ok-val` qualify; `unwrap`'s `(default-of A)` arm
   is inline C that names nothing of the Option. The question then moves to
   the call's result. If it is invoked on the spot (`((unwrap ff) 41)`), or
   bound by a `let` (sibling or nested) to a local that is itself only invoked
   (`closure_binding_escapes`), the closure goes nowhere and the local still
   drops it. 2400 B in 100 calls before, 0 now. Pinned by
   `sum-closure-payload-unwrap-dropped` (leak-checked: on the spot, sibling
   let, nested let, `unwrap-or`, `ok-val`, 100 turns). `sum-closure-payload-kept`
   gained the must-keep half: the projected closure returned, pushed into a
   vector (directly, through a nested let, from `unwrap-or`), each called after
   the heap has been reused. Found on the way, pre-existing on `main`: the
   named `plus1` in `(unwrap-or ff plus1)` leaked a 24 B box per call, as does
   every named defn passed into ANY generic's type-variable slot (`(pick plus1
   plus1)`: two). The box is a link-time constant, so that slot now asks for
   the shared static one (`static_ok`, `src/compiler/elab_call.c`), except
   for a `^construct` callee, whose sum payload is what this report's drops
   free (GCC flags a static address reaching `free` there). Its no-op header
   makes a later drop harmless. Pinned by `fn-value-at-tyvar-slot-static-box`
   (leak-checked: called on the spot, let-bound, in a struct field, as a
   `some` payload; 9696 B in 404 allocations before, 0 now).
3. ~~**Lets the CPS backend emits.**~~ **Fixed 2026-10-09.** In a function
   the CPS backend lowers (its body performs), the let's `(some <closure>)` is
   a cps->direct call (`CT_LETCALL`); the IR builder names the `let` on it
   (`sum_let`, `cps_bind_let_init`) and the emitter asks the direct emitter's
   question (`emit_let_binding_sum_closure_freeable`) with one relaxation --
   a `perform` in the let is not an escape of the arm binder
   (`closure_binding_escapes_reaped`), since the free waits for the outermost
   DK entry's exit, after every resume the entry sees -- and registers the
   live arm's closure with the entry boundary's reap under a tag switch
   (`emit_letcall_sum_closure_reap`, `__dk_reap_closure`), as a non-escaping
   closure env or a struct's fn fields are there. 2400 B in 100 allocations
   before, 0 now. Pinned by `tests/fixtures/sum-closure-payload-dropped-cps`
   (leak-checked: performed in the arm, in a sibling binding, an `Ok` arm, a
   `some?` test, 200 times from a performing loop). Found on the way, not
   this report's: `(let [ff (Some (fn ...))] (match ff (Some f) (f (perform
   ...))))` -- the constructor written directly -- evicts the function from
   the CPS backend ("indirect call (non-atomic args)"), where `(some ...)`
   does not. **Fixed 2026-10-12:** a constructor has no FnDef, so the call
   took the fn-VALUE route (`delegate_call_atomized`, `src/passes/cps_ir.c`),
   which refused any non-scalar argument it had to atomize, and a capturing
   closure is never safe to delegate. A constructor's `fn`-typed argument is
   now atomized as one word, as the arguments of `(some ...)`'s cps->direct
   call are; the delegated raw let names its `let` too (`letraw.sum_let`), so
   the live arm's closure gets the same reap (`emit_sum_let_closure_reap`),
   and the constructor spelling leaked 2376 B in 99 constructions before
   that, 0 after. `sum-closure-payload-dropped-cps` gained `(Some ...)`, an
   `(Ok ...)` arm and a 200-turn loop of the constructor spelling.
4. **A closure whose drop releases something** -- one capturing an `rc`, a
   fat closure or a Drop instance, or with inline C -- would need its deep
   drop glue and the ownership questions that come with it. (**Narrowed
   2026-11-06:** when the closure's result is a plain scalar, nothing it
   returns can reference a capture, and every use of the local only invokes
   it, so the local runs the full glue at scope exit
   (`closure_env_drop_ok_under_scalar_result`, `src/compiler/emit_core.c`,
   asked by `let_binding_sum_closure_freeable`). A captured Drop value is
   released exactly once; it was never released before. Pinned by
   `sum-closure-payload-drop-capture-dropped` (leak-checked: matched out and
   called, `unwrap`ped and called on the spot, 100 calls of each; 4848 B in
   202 allocations before, 0 now). Left: such a closure with a non-scalar
   result -- since 2026-11-07, one whose returned value no capture reaches
   (top) -- and inline C naming a capture.) (**Narrowed
   2026-10-09:** a closure whose env drop frees the box alone is dropped now,
   `closure_env_drop_frees_box_only` -- a struct capture is a copy in the box,
   and the glue releases only rc, owned fat and Drop-instance captures.
   Pinned by `sum-closure-payload-dropped`'s `struct-cap`. A closure capturing
   a `^mut` cell drops its env box too, and the 8 B cell is freed at the same
   exit: `mut_cell_escapes` and `let_binding_mut_cell_freeable` vouch for a
   closure wrapped in a fresh sum the let drops (`let_init_sum_payload_closure`)
   as they do for one bound directly -- `mut-cap`, 800 B in 100 allocations
   before, 0 now.)
5. **Owning non-closure payloads** -- an `rc` in an Option. The
   `option-rc-payload-turmeric-construction` fixture says outright that
   "nothing releases an Option's payload at scope exit". Not measured here:
   rc blocks sit in a global registry, so LeakSanitizer always reads them as
   reachable.
6. ~~**A `return` from inside a `while` in the local's scope.**~~ **Fixed
   2026-12-13.** In `(let [o (B (fn ..)) ^mut i 0] (while (< i 4) (if (= i k)
   (return (match o ..)) 0) ..) (match o ..))` the local was never dropped, on
   either exit, even without `^mut`: 24 B per call. Found 2026-12-13 beside
   [cps-closure-sum-across-signature-leaks](../archive/cps-closure-sum-across-signature-leaks.md).
   `emit_let_value` (`src/compiler/emit_expr.c`) collected the drop only for
   a body with no `return` in it; a body with one took the early-exit branch,
   which had the `any`, spine, box and env drops and not this one. It asks
   `let_binding_sum_closure_freeable` there too now, pushes the drop onto the
   early-exit channel as the local is bound -- the `return` arm puts its value
   in a temp before the channel fires, and the escape walk reads a `return`'s
   value as it reads the body's, so `(return h)` of a matched-out closure is
   an escape -- and runs it trailing on the fall-through path. A performing
   function was already covered by the entry boundary's reap. Pinned by
   `sum-closure-local-return-in-scope-freed` (leak-checked: both exits of a
   `while`, a `^mut` local, a nested let, a lambda that returns from its own
   body, a performing function; 11640 B in 485 allocations before, 0 now);
   `sum-closure-payload-kept` gained the must-keep half (the closure, the
   Option and a struct holding the closure, each handed out by a `return`).
   Still a leak, no early free: a `return` in a later binding's init, `(let [o
   .. x (? (f))] ..)`, since only the body is asked whether it returns.
7. **A `^mut` local the drop cannot own every store of** (2026-12-13). The
   drop admits a `^mut` local only when every `set!` stores a fresh value
   (`scp_mut_stores_ok`, `src/compiler/emit_expr.c`). Each store frees what it
   replaces, so the old closure must be dead at the store. Refused, so each
   leaks the closures the local built, as before: a store of a parameter, a
   global or any other non-fresh value (before 2026-12-13 a `^borrow`
   parameter stored here was FREED by the drop, a use-after-free); a store in
   a `match` arm on the local whose closure binder the arm names; a store
   while a `let` binds `(unwrap o)`; an alias of a `^mut` local; a `^mut`
   local a lambda captures (a shared cell). An ownership flag per path,
   cleared by a non-fresh store, would let the drop free what the local still
   owns. (**Narrowed 2026-12-15:** that flag exists now for a store of a
   value the local does not own -- a parameter, a global, any non-fresh
   value that does not name the local -- and for an init that is one. The
   local carries `int <name>__own`, set from the init; a store releases what
   it replaces under the flag, then sets it to whether the new value is
   fresh, and the scope drop runs under it (`scp_mut_needs_own_flag`,
   `emit_scp_set_own_update`, `src/compiler/emit_expr.c`; both `let`
   emitters). Pinned by `sum-closure-mut-local-nonfresh-store-freed`
   (leak-checked). Still refused: a store in a match arm that names the
   binder, beside a projection `let` (`(unwrap o)`), a value naming the
   local, an alias, a captured local, a body with a `return`, and a
   performing function's reap. Found on the way: a function whose arm
   CALLS the payload, `(Some f) (f x)`, counted as a projector of it --
   `expr_names_binding` missed a call through a binder (kept in
   `call_.fn_binding`) -- so `(let [a (run-opt o 1)] ..)` refused every
   store; fixed, `nested-*` in the fixture.)

## Fix directions

- For (3), give `emit_cps_ir.c`'s let lowering the same scope-exit hook the
  closure env and `any` drops already have there.
