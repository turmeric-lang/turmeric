# An effectful function called through a local name is refused

**Narrowed a seventh time 2026-12-09: a PURE captureless lambda called from
another lambda in a performing function runs** -- `(let [g (fn [x : int] :
int (+ x 1)) f (fn [] : int (g 10))] (+ (f) (perform (Ask))))` evicted the
function (`BODY-STRUCT-CORE`: the `let g = __fn_N` node). `g` is kept as an
alias because `f` captures it (`cps_ir_kept_global_alias`), but
`cps_ir_let_global_fn_alias` refused it whenever the `let` body performed:
it asked `closure_binding_escapes`, which reads every `perform` as an escape
-- a guard for an env a second resume could free twice. An alias's value is a
global's address, with no env, so it now asks
`closure_binding_escapes_reaped`, which still walks the perform's arguments
(`src/passes/cps_ir.c`). A capturing `g`, and a `g` that performs, already
took other routes and ran. Pinned by
`tests/fixtures/cps-pure-lambda-called-from-closure` (leak-checked; the
perform after and before the call, a chain of two helpers, and a
`^multishot` handler resuming twice; every line equals `tur --interpret`,
which needed its own fix -- see
[aggregate-mut-captured-by-lambda-copied-compiled](../archive/aggregate-mut-captured-by-lambda-copied-compiled.md)).

**Narrowed a sixth time 2026-11-07: a capturing `letrec` of SEVERAL members
runs** -- `(letrec [ev (fn [i] ... (perform (Ask)) ... (od ...)) od (fn [i]
... (ev ...))] (ev 4))`, the members capturing one another and a local of the
enclosing function. The one-member lowering applies per member now: a
`letrec` whose every member is a capturing lambda only ever called, saturated
-- from the body or from a sibling's lambda, which `pap_calls_saturated`
already admits -- is lowered like a `let` of a local closure, member by
member (`local_closure_shape` over `local_closure_member`, `letrec_group`,
`src/passes/cps_ir.c`). A call through a member from a sibling's body is the
nested rewrite of 2026-10-12 (`nested_alias_rewrite`), so it is the member
lambda's own CPS call with its env box first. The group shares one protocol:
it is effectful when any member is, and every member must be colored. The
boxes are built with the direct emitter's letrec knot -- a slot for a member
bound later is zeroed and patched once that member is -- which the CPS raw-let
emitter now drives (`letraw.knot_let`, `emit_letrec_knot_*` exported from
`src/compiler/emit_expr.c`, used in `emit_letraw`), and each box is reaped at
the entry boundary like a one-member group's. Pinned by
`tests/fixtures/cps-capturing-letrec-mutual-called-in-place` (leak-checked;
tail and non-tail calls between the members, a three-member chain, both
members performing different effects, a member that also calls itself, float
and struct captures, the body performing around calls of both members,
two-parameter members, the group nested in a capturing lambda, a 2,000-turn
mutual loop, 100 calls under one counting handler; every line equals
`tur --interpret`) and `cps-capturing-letrec-mutual-deep` (compiled only;
1,000,000 performing turns in flat C stack).

**What is left: a lambda that RETURNS a function** -- `(let [mk (fn [k] (fn
[n] (+ m k n (perform (Ask))))) g (mk 2)] (g 1))`. The inner lambda's one
value use is the `return`, which the E2 tally reads as unthreadable; admitting
it needs the call sites of `mk` to be let locals only ever called, and the
local's call to thread through the E2a registry the way a thread local's does
(`call_threads_via_registry`), with the returned box reaped at the boundary.

**Narrowed a fifth time 2026-10-12: a lambda called from inside ANOTHER
closure runs** -- `(let [f (fn ...perform...) g (fn [n] (* 2 (f n)))] (g 1))`,
capturing or captureless `f`. The rewrite that makes a call through `f` the
lambda's own CPS call (`pap_register_let`) was registered only while the `let`
binding `f` was translated, and `g`'s body is a separate lifted function where
`f` is a capture. `pap_calls_saturated` now admits a closure literal that
captures the variable and only calls it, saturated, in its own body; and the
translation of that body finds the `let` that bound the capture (a lazily built
program-wide index, `nl_lookup`, `src/passes/cps_ir.c`) and applies the same
rewrite (`nested_alias_rewrite`), with `safe_to_delegate` refusing to delegate
such a call. A captureless `f`'s alias binding is kept when a closure captures
it (`PapInline.keep_binding`; the env copies it) and admitted as a thin fn
local (`cps_ir_kept_global_alias`). Pinned by
`tests/fixtures/cps-local-lambda-called-from-another-closure` (leak-checked;
non-tail and tail calls in `g`, `f` also called directly, `g` performing around
the call, a three-level chain, two arguments, 100 calls from a loop; every line
equals `tur --interpret`; passes the JIT harness).

**Narrowed a fourth time 2026-10-10: a CAPTURELESS lambda used through the
local and as a value runs too** (see "Fixed 2026-10-10" below), and so does
one only ever passed on. **What is left:**

- a lambda that RETURNS a function;
- a capturing `letrec` of more than one member (mutual recursion) -- fixed
  2026-11-07, see above.

(A lambda called from inside another closure was on this list until
2026-10-12; see above.)

**Narrowed a third time 2026-10-09: a CAPTURING lambda used both through
the local and as a value runs** (see "Fixed: a value use as well as calls"
below). That shape was worse than this report said: it was not refused, it
compiled and aborted `tur: unhandled effect (tag 2)` at run time. Before
that, the same day, the capturing shapes called in place and the
captureless shapes were fixed.

Each is still refused, honestly, at compile time ("this effect operation has
no lowering here"); `tur --interpret` runs them.

**Severity: low-medium** (was medium). This is a compile-time refusal of a
correct program, not a wrong answer, and the ordinary idioms (a helper
lambda, a capturing loop, a helper both called and handed on) now compile.
Found 2026-10-09 while fixing
[effect-row-lost-under-match-cast-letrec](../archive/effect-row-lost-under-match-cast-letrec.md).

## Repro (still refused)

```turmeric
(defeffect Ask [] : int)
(defn v4 [m : int] : int
  (let [mk (fn [k : int] : (fn [int] int)
             (fn [n : int] : int (+ m k n (perform (Ask)))))
        g  (mk 2)]
    (g 1)))
(defn main [] : int
  (println (handle (v4 5) (Ask [] k) (resume k 10)))   ; 18
  0)
```

The shapes the earlier repros carried -- `v2`, a lambda called from inside
another closure, and `v3`, the capturing mutual `letrec` -- compile and run
now (`cps-local-lambda-called-from-another-closure`,
`cps-capturing-letrec-mutual-called-in-place`).

## Root cause (what is left)

The rewrite below needs every use of the local to be a saturated call
(`pap_calls_saturated`). A use as a value -- an argument, a `return`, or a
capture by a closure that does more than call it -- means the lambda can be
called from where nothing threads the caller's continuation, so it stays an
fn value; the E2 threadability tally then decides it. A lambda RETURNED from
another lambda has exactly one value use, the return, which the tally reads
as unthreadable (`uses=1 ok=0`), so its effect taints every performer in the
program.

## Fix directions

- A fn-returning lambda: the direct call to its lifted `__fn_N` returns the
  int64 carrier, not the closure (pr-386, `Binding.is_lifted_lambda`), so it
  needs the closure protocol too. The local that receives the result (`g`)
  holds a closure box like a thread local does, so its call could thread
  through the E2a registry (`call_threads_via_registry`) once the tally reads
  the return as threadable -- which needs every call site of `mk` to be such
  a local -- and the box is reaped at the boundary like a fresh-call env
  (`cps_fresh_call_env_freeable`).

## Fixed (2026-10-10): a value use as well as calls (captureless)

`(let [g (fn [n : int] : int (+ n (perform (Ask))))] (+ (g 1) (app g 2)))`
was refused. A captureless lambda's value is its direct entry, so the let's
init is a bare `EX_VAR` naming the lifted `__fn_N`, and `g` carries no
`closure_fn_binding`: the E2 tally counted the init as the lambda's one
value use -- unthreadable (`uses=1 ok=0`) -- and never saw `(app g 2)`,
which is a use of `g`. `__fn_N` stayed unthreadable, its effect tainted, and
every function performing it was refused.

- **The alias.** Before the tally, `thin_alias_collect`
  (`src/compiler/emit_cps_ir.c`) records each immutable local bound to a
  captureless lifted lambda that no nested closure captures and that is not
  the all-calls rewrite's (`cps_ir_let_global_fn_alias`). The tally reads
  such a local's value uses as the lambda's (`fvm_ref_slots`), not its init;
  so do the withdrawal (`arg_fnval_binding`) and the parameter's thread
  safety (`param_is_thread_safe`), so a value passed where a call through it
  does not thread still withdraws the lambda.
- **The call.** When the body also calls through the local, it is a thin
  thread local (`cps_ir_thread_local_add(vb, false)` in
  `thread_local_visit`): the call goes through the registry keyed on the
  entry address (`e2a_lookup_key`'s `(intptr_t)g`), which already existed for
  this case.
- **The binding.** `let g = __fn_N` is a `CT_LETVAL` with a `TY_FN` binder,
  which the core check refused; `letval_thin_fn_local_ok` admits it for such
  an alias, and the emitter spells the conversion
  (`g = (int64_t)(intptr_t)__fn_N;`).

Captured, stored in a struct, or returned, the alias stays out of the table
and those programs are refused at compile time as before. Pinned by
`tests/fixtures/cps-local-thin-lambda-value-and-call` (leak-checked; every
line equals `tur --interpret`): called then passed, passed then called in
tail position, the call after a `perform`, passed only, a 100-turn loop, and
one counting handler shared by the direct and threaded calls. No snapshot
moved (3678 passed).

Found on the way and fixed the same day, two more refusals of correct
programs (neither was filed):

- **An unused higher-order function tainted its effect for the whole
  program.** `(defn app [h : (fn [int] #fx{Ask} int) x : int] #fx{Ask} : int
  (h x))`, never called: its parameter has no value to thread, so `(h x)` is a
  whole-body delegation, which seeds the base taint -- and every `(perform
  (Ask))` elsewhere was refused until `app` was deleted. A user function
  nothing reaches (no call, no value reference, not exported or `export-as`,
  not `main` or an instance method, its name in no inline C) now taints
  nothing (`fn_unreached`, the concrete twin of `generic_unreached`). Pinned
  by `cps-unused-hof-does-not-taint`.
- **A pure higher-order call inside a handler clause.** `(Ask [] k) (resume k
  (app dbl 5))` refused the whole program: `app` is colored (it calls through
  its fn parameter), so the call was a `CT_TAILCALL`, which the case grammar
  does not admit. Inside a case, a colored callee with a runtime-pure row that
  cannot await now runs on its direct entry (`case_call_runs_direct`,
  `src/passes/cps_ir.c`). Pinned by `cps-handler-clause-calls-pure-hof`
  (leak-checked; `^fat` parameter, a `let` in the clause, a self-handling
  colored callee).

Also seen, not fixed: a call through a global `def` alias of a higher-order
function, `(def f app)` then `(f (fn [n] ...) 1)`, is refused, with a
spurious TUR-W0033 ("handler clause ... is unreachable") and a 37-byte leak in
`tur` itself (`fatbox_intern`, `src/compiler/emit_module.c`): the struct-copied
`EmitCtx`s the direct emitter makes for handler functions and thunks
(`emit_effects.c`, `emit_expr.c`) hand back only `tmp_n`, so an entry they
intern is dropped by the parent.

## Fixed (2026-10-09): a value use as well as calls (capturing)

`(let [g (fn [n : int] : int (+ m n (perform (Ask))))] (+ (g 1) (app g 2)))`
compiled and aborted. The value use `(app g 2)` is a threadable argument
position, so the E2 tally admitted `__fn_N` as threadable (its env-taking
`__cps` twin registered against its direct entry) and nothing tainted
`Ask` to the fiber; but the tally never counts a CALL through the local as
a use, and the CPS translation lowered `(g 1)` as the direct emitter spells
it, `__fn_N((void *)g, 1)` -- the lambda's direct entry, which installs a
fresh root. The `perform` inside found no handler: `tur: unhandled effect
(tag 2)`, from a program that type-checked and compiled.

- **Thread locals.** Beside the thread PARAMS, the classifier now registers,
  per round, the thread LOCALS (`thread_local_visit`,
  `src/compiler/emit_cps_ir.c` -> `cps_ir_thread_local_add`,
  `src/passes/cps_ir.c`): an immutable `let`-bound local holding a fresh
  capturing lambda that is threadable and that the let's body (or a later
  sibling init) also calls through the local. A local the env-call rewrite
  already owns (every use a saturated call) is left to it; a local a nested
  closure captures is left alone (that closure's call would run from its
  own body, where the local is an env field this registration does not
  name -- the `g` calls `f` shape above, still refused).
- **The call.** A call through a thread local lowers like an empty-row call
  through a fat thread param (`call_threads_via_registry`, both the tail and
  the bind arm): a `via_registry` tailcall, the continuation reified as a
  heap join when the call is not in tail position. The emitter's fat
  dispatch (`emit_e2a_fat_dispatch`) reads slot 0 of the env box -- the
  lifted entry -- looks it up in the E2a registry and calls the env-taking
  twin with the box, the arguments and the caller's continuation, so the
  lambda's `perform` reaches the caller's handler. The same effect-row arm
  that admits a thread-param call admits a thread-local one;
  `safe_to_delegate` refuses the call (delegated, it would be the direct
  entry again).
- **Naming.** The callee is spelled by `name_for_binding`
  (`registry_callee_name`), the let local's id-suffixed name, which is also
  how a lifted continuation's frame read-out spells it: when the call sits
  after a `perform` in the let, the local rides the frame env as the int64
  scalar the existing E2c capture carries (`cap_add_fn_scalar`).
- **The box.** The env box is reaped at the DK entry boundary, as a freeable
  closure's is -- including when the let's body performs:
  `cps_closure_env_freeable` asked `closure_binding_escapes`, which reads a
  `perform` as an escape, and so refused every let whose body performed
  (24 B a run, every CPS-lowered let of a capturing lambda whose let
  crossed a `perform`, pre-existing). The reap frees at the outermost DK
  entry's exit, after every resume the entry sees, so it asks the reaped
  owner's variant (`closure_binding_escapes_reaped`) now.
- Not changed: a thread local's lambda called from a function the classifier
  evicts for some other reason still runs from a fresh root -- the same
  exposure a thread PARAM has, since withdrawal (`fnval_withdraw_walk`)
  runs before classification.

Pinned by `tests/fixtures/cps-local-closure-value-and-call` (leak-checked;
every line equals `tur --interpret`): called then passed; the call after a
`perform` (a captured local in a lifted continuation); the call in tail
position; called twice and passed twice; a two-parameter lambda; passed to
a recursive loop that calls it 100 times; the direct call and the threaded
one sharing one counting handler. Measured: the fixture suite is unchanged
otherwise (3667 passed, no snapshot moved).

## Fixed (2026-10-09): the capturing shapes

- **The call.** A capturing closure's value is its env box, and its lifted
  lambda takes that box as its first parameter; the direct emitter already
  spells a call through the local `__fn_N((void *)g, x)`. An immutable local
  bound to a fresh capturing lambda whose every use is a saturated call
  (`cps_ir_let_local_closure`, `src/passes/cps_ir.c`) is registered with the
  alias machinery as an env call (`PapInline.is_env_call`): each `(g x)`
  becomes `(__fn_N g x)`, the lambda's own CPS call, which threads the
  continuation. Unlike the captureless alias the binding stays, since the
  box is still built. Only a lambda whose effects may leave it qualifies (its
  declared or inferred row is not runtime-pure); a pure one keeps the direct
  path. `safe_to_delegate` refuses the `let` (and the calls) so it is not
  delegated whole.
- **The classifier.** The tally records the lambda as a callee and an alias
  target, so it is direct-only (no fn value), and `fn_sig_ok` admits a
  direct-only capturing lambda (`src/compiler/emit_cps_ir.c`).
- **`letrec`.** A one-member `letrec` whose lambda reaches itself only by
  saturated self-calls is lowered like the `let`. Inside the lambda, a call
  through the member is a call of the lambda with its own env parameter
  (`cps_self_env_call`, mirroring the direct emitter's `tco_is_self_call`),
  and a self tail call in a closure's `__cps` body is now a backedge, as it
  already was for a named function: 1,000,000 performing turns run in flat
  C stack.
- **The box.** The let's env box is reaped at the DK entry boundary, like a
  freeable closure. Every use being a call, it never leaves the let; a
  scalar result points into nothing, and otherwise the drop glue must free
  the box alone (no rc, owned fat closure or Drop-instance capture, no
  inline C). This also frees the box of a PURE capturing lambda let-bound
  in a colored function whose body performs, which used to leak 24 B per
  run: `closure_binding_escapes` reads a `perform` as an escape, so the
  existing freeable test never passed.
- Found on the way, pre-existing on HEAD, both back ends: a mutually
  recursive `letrec` of capturing closures never freed its member envs -- the
  members capture one another, so each read as escaping into a sibling's env
  (64 B per call of a two-member loop). When no member leaves the body and
  each member's lambda only calls the others, the group is dead at scope
  exit and every box is dropped (`letrec_members_confined`,
  `src/compiler/emit_expr.c`; the drop glue releases no closure capture, so
  it is one free each). Pinned by `letrec-mutual-capturing-envs-freed`
  (leak-checked: two- and three-member groups, 100 calls each). The
  EFFECTFUL mutual `letrec` is still refused (above).
- Found on the way, pre-existing on HEAD: a mutual-tail-call group's entry
  stub zero-filled the other members' scalar slots as `(int64_t){0}`, which
  the JIT's C front end refuses ("braces around scalar initializer"), so
  `cps-local-fn-alias-called-in-place` fell back to cc under `tur jit`. A
  scalar slot's zero is now a cast.

Pinned by `tests/fixtures/cps-capturing-local-lambda-called-in-place`
(leak-checked). It covers:
- tail, non-tail and repeated calls;
- float and struct captures;
- a box crossing a `perform` in the caller;
- calls under `match` and `if`;
- a nil result;
- a lambda whose only effect is a colored callee's;
- a lambda built on every loop turn;
- cstr, struct and Option results;
- `letrec` loops (tail, non-tail, float, nested in a capturing lambda).

`tests/fixtures/cps-capturing-letrec-loop-deep` (compiled only) runs
1,000,000 performing turns of a capturing `letrec` loop. Every line equals
`tur --interpret`. Both pass the JIT harness and run clean under
`-fsanitize=function`. Measured: the fixture suite is unchanged otherwise
(3655 passed, no snapshot moved), `check-emitted-float-conversions.py
--corpus` reports none, and the source type fuzzer at seed 3333 is at its
baseline (282 ok, 0 bugs).

## Fixed (2026-10-09): the captureless shapes

- **`let` alias.** An immutable local holding a global fn, named or a lifted
  captureless lambda, is registered with the translator's existing alias
  machinery when every use is a saturated call (`cps_ir_let_global_fn_alias`,
  `src/passes/cps_ir.c`, beside the fn-PARAM alias of
  [cps-let-alias-of-effectful-fn-param-refused](../archive/cps-let-alias-of-effectful-fn-param-refused.md)).
  The binding is dropped and each call is rewritten to a direct call to the
  global. A generic target and one whose result is a function are left out.
  `safe_to_delegate` no longer delegates a call through such an alias (or
  through a `letrec` member) of a colored global: delegated, it would run
  the global's direct entry from a fresh root.
- **`letrec`.** A captureless member is lifted to a global and names its
  lambda in `source_binding` (`elab_letrec`). A call through it, including
  the lambda's own self-call, is rewritten to a direct call to the lambda
  (`cps_ir_letrec_member_target`, beside `pap_maybe_rewrite`). A `letrec`
  whose members are all such globals binds names, not values, so its body is
  all the translator lowers.
- **The tally** (`expr_collect_effects_acc`, `src/compiler/emit_cps_ir.c`)
  records such an init as a CALLEE of the target, not a value use and not an
  address taken. A value use of a `letrec` member counts as a use of its
  lambda (`fvm_ref_slots`). A lifted lambda with no value use at all, held
  by such an alias, is no fn value (`direct_only_add`): nothing calls it
  from a fresh root, so it is no fiber source.
- `pap_calls_saturated` gained a `match` arm and falls back to the shared
  operand enumeration for the other kinds. A nested fn definition still
  refuses, since it may capture the alias.

Pinned by `tests/fixtures/cps-local-fn-alias-called-in-place`. It covers:
- a let-bound lambda, tail, non-tail and called twice;
- a let alias of a named fn, with an `int` and with a `float` result;
- a `letrec` loop that performs on each of 100,000 turns;
- mutual recursion between two members;
- a call through the alias under a `match` arm.

Every line equals `tur --interpret`. The fixture is leak-checked, passes the
JIT harness and runs clean under `-fsanitize=function`. The effect pass's
half of this (the false TUR-W0033 these shapes drew) was fixed under
[effect-row-lost-under-match-cast-letrec](../archive/effect-row-lost-under-match-cast-letrec.md);
the fixture's `unexpected.stderr` pins it.
