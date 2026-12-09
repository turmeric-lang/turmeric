# A capturing `async` body's closure env is never freed

**Narrowed a sixteenth time 2026-11-30 (later the same day): a spawn of a
lambda written at the spawn, when that body settles, is a run of it.** The
fifteenth narrowing read a settled spawn of a LOCAL as a call. The same holds
for a lambda written right at the spawn: what it does with a closure it
captures while it runs is what its body does, as the fourteenth narrowing
already read for an awaited one (`EX_ASYNC` over an `EX_CLOSURE`,
`binding_escapes_impl`, `src/compiler/emit_core.c`). The lambda's box drop
must free the box alone, and a let-bound closure it captures must pass the
settled spawn's drop gate, since its result is the future's value now. So
`(let [g (fn [] ...)] (drive (async (fn [] (+ (g) 1)))))` frees `g` at the
let's exit.

The shape this was for is the one the fourteenth narrowing left:
`(defn spawn-it [f : (fn [] int)] : ptr<void> (async f))`. `(async f)` on such
a parameter is the thunk `(fn [] (f))`, and when the backend does not emit
that thunk, it has run `f` and returned by the time `spawn-it` does. The
elaborator's mask cannot know that. It is inferred before the backend
chooses, and a thunk the backend DOES emit can park: a lambda handed in that
may await makes it a rank-2 awaiter
([await-parks-only-to-the-nearest-c-frame](../archive/await-parks-only-to-the-nearest-c-frame.md),
sixth pass). So emission re-asks the mask's question for a callee's fn
parameter (`emit_param_spawn_settled_nonretain`), under the elaborator's
gates (no inline C, a `perform` is an escape), following a function that
hands the parameter on, a few calls down. It only adds bits. Two owners read
it, both during emission:

- the escape walk's call arm: a let-bound closure handed there is freed at
  its let's exit;
- the call site of a lambda written at the call: dropped after the call
  through the closure pending list (`clo_pending_push`,
  `src/compiler/emit_expr.c`). The proper-tail-call spelling now refuses
  while such an entry is pending, as it does for the other three lists.

Each checks the env it frees: its drop must release nothing the spawned
result can view.

Pinned by `tests/fixtures/async-settled-lambda-spawn-freed` (leak-checked,
with the live count). It covers a lambda at the call, a local called again, a
function that forwards its parameter, a Drop capture under a scalar result, a
`(fn [int] int)` parameter a spawned lambda calls, and a let-bound closure a
spawned lambda calls. Before, each leaked 24 B, and a `Res`, a call.
`async-fn-param-spawn-held` is the counter-case now, still a known leak:

- a lambda that may await (the backend emits the thunk);
- a result that may view a Drop capture;
- a spawned lambda that parks after, or before, calling a let-bound closure.
  A wrong free there is a use-after-free under the gate.

`async-of-fn-param`'s `run-held`, which spawns into a let and reads the
future later, frees its lambdas too. Checked against the previous commit:
every fixture's emitted C differs only in those two, and none of the 823
turmeric-spices files that emit (`880604a`) changes.

Not reached: a let the CPS backend lowers decides its frees while that
backend is still classifying (`cps_closure_env_freeable`), when "known
direct" answers no. So a closure such a let hands to `spawn-it` is still
kept. A lambda written at the call in such a function is freed, because the
direct emitter emits that call. A `^fat` parameter is spawned as the caller's
own box, whose body cannot be named, so the callee cannot know it settles.

**Narrowed a fifteenth time 2026-11-30: a spawn whose body has settled when
it returns is a call.** Every narrowing so far treated a spawn not awaited
where it is written as a possible escape: the body may be parked when the
let exits. But only a body the CPS backend emits can park. Any other runs
inline on the spawning thread and has returned by the time `(async f)` does:
the emitter already writes that into the program (`tur_async_direct_body =
1`, `emit_async_direct_body`) and the runtime enforces it -- an await under
such a body finds `__dk_entry_depth` off the body's root and refuses the park
("would park below a direct-style call"). So the escape walk reads that spawn
as an invocation (`emit_async_spawn_settles_inline`, `EX_ASYNC` in
`binding_escapes_impl`, `src/compiler/emit_core.c`), under the gate a spawn
that owns its box passes (the env's drop releases nothing the result can
view), and the let frees the box at its scope exit: no copy, no count.

The walk asks only while a program is being emitted
(`emit_set_escape_walk_program`), and only of a classification that is
finished and current (`emit_cps_ir_known_direct`): the walk also runs from
inside the backend's classification, which it must neither start nor read
half-built. A thread-backed spawn (`on_thread`) and a body whose function
cannot be named answer no and keep the earlier rules.

A body that captures a `^mut` cell is never CPS-emitted, so this closes the
cell shapes the counted box could not take -- a cell bound in an outer let,
and a cell-capturing closure a lambda in the scope also spawns -- with no
counted cell. Pinned by `tests/fixtures/async-settled-spawn-is-a-call`
(leak-checked, with the live count; 1680 B in 84 allocations before). The
copy and the counted box remain what a PARKING body and a thread-backed one
take. The thirteenth narrowing's cell hand-over (`cell_owned_by_share`) is
now reached only by a thread-backed body that captures a cell, which no
fixture drives: `async-shared-env-mut-cell` takes this rule instead.

Found on the way:
[closure-returning-affine-capture-drops-it-twice](../archive/closure-returning-affine-capture-drops-it-twice.md)
-- a let-bound lambda that hands back its own Drop capture, called once, had
the capture dropped by the let and again by the result's holder. Not an async
bug (a plain call does it), but the new rule would have brought the spawned
form to the same double drop, which is how it was seen; the let's free is
gated now, and the report stays open for its root.

**Narrowed a fourteenth time 2026-11-29 (later the same day): a counted box
a lambda in the scope captures, and a lambda handed to a function that spawns
its parameter.** Two shapes.

*A multi-spawned local another lambda captures.* The shared env refused a
local some lambda in its scope captured: that lambda is a lifted function,
emitted before the let that marks the box counted, so its spawn could not
take a reference. The spawn asks for the counted box itself now: a spawn of a
CAPTURE of the current lambda whose env a copy does not describe marks the
lambda counted (`Closure.emit_state->spawn_shared`) when the box's allocation
has not been emitted yet (`alloc_emitted`) and the closure qualifies on its
own (`closure_env_spawn_shareable`, no `^mut` cell), then retains and owns its
reference. That decision sits in one record every copy of the `Closure`
shares: the CPS mark pass clones the `Closure` of an `EX_CLOSURE`
(`cps_mark_expr`), so the copy a let's init holds is not the one the spawn
reaches through the binding. (As first pushed, `6a59fb7d`, the flag was kept
by value, and a spawn of a closure a FACTORY built retained a count the
factory never allocated -- a heap-buffer-overflow, fixed the same day; a box a
call handed back is now left alone, `closure_head_init`. Pinned by
`tests/fixtures/async-captured-spawn-box-kept`.) The let, emitted later, finds the box counted and releases its own
reference at scope exit; a let that cannot free it simply never releases, the
leak it was before. Every spawn of a closure local that owns nothing of its
box records that on the binding (`Binding.capture_spawn_unowned`), which the
let reads instead of the old "is it captured at all" walk. And a helper lambda
that RETURNS the future, `(fn [] : ptr<void> (async body))`, is freed by its
let: a future is the runtime's allocation and never points into the env of
the lambda that spawned it (`closure_tail_is_spawn`). Pinned by
`tests/fixtures/async-shared-env-captured-spawn` (leak-checked, with the live
count: a spawn in the capturing lambda and one in the let, a body still
parked when the let exits, a spawn two lambdas down, a let inside a lambda, a
spawn from a `while`; 1224 B in 51 allocations for 51 calls of the first).

*A lambda handed to a function that spawns its parameter.* `(defn run [f :
(fn [] int)] : int (await (async f)))` -- `(async f)` on such a parameter is a
thunk `(fn [] (f))` that captures `f`, so the parameter read as retained and
each caller kept the env it passed (24 B a call). An awaited spawn of a lambda
written right there has settled when the await returns and the spawn dropped
its box, so when that drop frees the box alone the escape walk reads the
lambda's BODY (`EX_AWAIT` over an `EX_ASYNC` of an `EX_CLOSURE`,
`binding_escapes_impl`): it calls the parameter, which retains nothing. Pinned
by `tests/fixtures/async-fn-param-spawn-awaited` (leak-checked: once, twice,
through an outer function, a Drop capture, a named local passed twice).

Found on the way and fixed with it, both memory errors:
[async-spawn-copy-double-frees-instance-boxed-capture](../archive/async-spawn-copy-double-frees-instance-boxed-capture.md)
(the eighth narrowing's per-spawn copy double-freed a capture a generic
instance boxed, on `main`; and the twelfth's share glue was overwritten by the
same instance's glue variant, a use-after-free on this branch only) and
[async-of-fat-fn-param-jumps-into-the-box](../archive/async-of-fat-fn-param-jumps-into-the-box.md)
(`(async f)` on a `^fat` parameter called the box as code).

**Narrowed a thirteenth time 2026-11-29 (later the same day): the shared env
takes a `^mut` cell.** The shared env refused a `^mut` cell capture because
the cell is its let's to free, and a counted box may outlive the let. When
the cell is bound in the same let and the closure is its only holder
(`let_binding_mut_cell_freeable` with the closure counted dead), the let now
hands it over (`Binding.cell_owned_by_share`, `let_share_cells`): the share
glue frees it with the last reference, and the let's cell free skips it. The
let's own body may still read it, holding its reference until its exit. A
cell two closures capture stays the let's and both boxes are kept. Pinned by
`tests/fixtures/async-shared-env-mut-cell` (leak-checked: both spawns update
the same cell, the let reads it after them, 50 turns; 1664 B in 104
allocations before); `async-let-bound-body-env-kept`'s `cell` takes this path
now. A body that PARKS while capturing a cell is compiled direct-style --
TUR-W0044 says so at compile time -- and its park is refused at run time, a
CPS-coverage limit, not this report's.

**Narrowed a twelfth time 2026-11-29: a multi-spawned local whose env a copy
does not describe.** A let-bound lambda spawned more than once, some spawn
not awaited, capturing a Drop-instance value (or an owned `^fat` closure)
kept its box, the capture with it: no one spawn may own the box, a byte copy
per spawn would release the capture twice, and the let could not drop a box a
parked body may still run. Such a box is now counted
(`Binding.spawn_share_closure`, `Closure.spawn_shared`; `let_mark_spawn_owned`,
`src/compiler/emit_expr.c`): it is allocated with a `uint64_t` reference
count after the env struct, set to 1 for the let, and a header glue
(`__share_glue_<env>`) that drops one reference and runs the env's own glue
when it was the last -- so every existing drop site, the async runtime's
included, is a release with no runtime change. Each spawn retains
(`TUR_ATOMIC_ADD_FETCH_U64`, so a thread-backed spawn is covered) and owns its
reference; the let's scope-exit drop is the let's. Refused, keeping the box as
before: a `^mut` cell capture (the let frees the cell itself), a result that
may view a capture (the last release may come when a spawn settles, while its
future's value lives on), and a local some lambda in the scope captures (that
lambda's spawns are emitted before the let marks the box). Pinned by
`tests/fixtures/async-shared-env-multi-spawn` (leak-checked, with the live
count: two spawns driven where written, a body still parked when the let
exits, 50 turns; 1248 B in 52 allocations and 52 live `Res` before).

Found on the way and fixed with it: `(async f)` on a `(fn [] T)` PARAMETER
emitted C that did not compile -- such a parameter is a rank-2 poly fn value,
not a TY_FN, so `elab_async` wrapped it in a thunk that returned it instead
of calling it (`tests/fixtures/async-of-fn-param`).

**Narrowed an eleventh time 2026-11-29 (later the same day): locals,
binders and constructors in the result.** `closure_result_may_view_capture`
read any let-bound local or match binder in result position as a possible
alias of a capture, and any constructor as keeping one. It follows them now:
a `let` binding to its init, a match binder to the scrutinee (a `^mut` one
answers "it may": a `set!` could have replaced it), a constructor to its
arguments, and the erasing wrappers (`cast`, reinterpret, poly-wrap) to their
operand. A call's argument is asked only if it names a capture or one of
those locals -- which also closes a hole the old walk had: `(let [r
(view-of w)] (id r))` named no capture at the call, so it read as no view.
Pinned by `tests/fixtures/async-drop-capturing-local-result-dropped`
(leak-checked: a local, a constructor over a number read from the capture, a
match binder; 4848 B in 202 allocations and 202 live `Res` before) and the
counter-case `async-drop-capturing-viewing-result-kept` (the same shapes over
an inline-C reader: both envs kept, 2 live).

Two holes in the tenth narrowing, found while writing that counter-case and
fixed with it: `callee_param_result_may_view` trusted the callee's declared
result KIND, and a carrier sum (`some`'s `(Option A)`) reads as a plain
integer there, so `(match (some (name-of w)) (Some s) s ...)` dropped the env
under a live view; and the plain-number test read a node's type without
looking under it, where `some`'s generic argument reaches the carrier as an
`int` reinterpret of the `cstr`. The call's own type is the caller's to check
now, and a plain number is one only when no erasing wrapper under it holds
something else (`crv_is_plain_number`).

**Narrowed a tenth time 2026-11-29: a tail call whose arguments name a
capture.** `(fn [] : cstr (size-of (peek w)))`, with `w` a Drop value, kept
its env: `closure_result_may_view_capture` read any call that names a capture
as a view of it, though `size-of` returns a literal. It asks the callee now
(`src/compiler/emit_core.c`): a direct call to a named global function views
a capture only through an argument that names one, can carry a pointer (not a
plain number), and lands in a parameter the callee's result may view --
`callee_param_result_may_view` (`src/compiler/elab_call.c`), the borrow
hoist's body walk: a bare use of the parameter, inline C, or a callee it
cannot see answers "it may". A constructor, a closure, an indirect or a
dictionary call still counts as a view. The predicate is shared with
`sum-closure-payload-never-dropped`'s let-bound closures, which gain the same.
Pinned by `tests/fixtures/async-drop-capturing-call-result-dropped`
(leak-checked, with the live count: a number read out of the capture, and the
capture itself handed to a `^borrow` reader; 4872 B in 203 allocations and
203 live `Res` before, none now).

**Narrowed a ninth time 2026-11-28 (later the same day): any box-only env,
and the CPS backend's let.** The per-spawn copy below no longer needs plain
numbers: any env whose drop glue frees the box and nothing else
(`closure_env_drop_frees_box_only` -- a struct capture is a copy in the box, a
`cstr`, pointer or `any` capture a word no glue frees) is copied, except one
capturing a `^mut` cell: `mut_cell_escapes` frees the cell once every closure
capturing it is freeable by its let, which the mark makes true while a copy
may still read the cell (`closure_env_spawn_copyable`,
`src/compiler/emit_expr.c`). And a let the CPS backend lowers takes the same
mark (`emit_let_try_spawn_copy`, asked by `cps_let_mark_spawn_owned` with
that backend's own reap rule, `cps_closure_env_freeable`), which also covers
a single unawaited spawn in a CPS let whose scope can capture a continuation:
a resumed continuation re-runs the spawn on a copy of its own, and the reap
runs after every resume the entry sees. `async-let-bound-body-env-copied-per-spawn`
gained a struct capture, a `cstr` capture, and three performing functions;
`async-let-bound-body-env-kept` gained a `^mut` cell spawned twice (both
spawns must update the same cell).

**Narrowed an eighth time 2026-11-28: a let-bound lambda spawned more than
once, some spawn NOT awaited -- when its captures are plain numbers.**
`(let [body (fn [] ...)] (+ (drive (async body)) (drive (async body))))`, and
the same from a `while`, kept its box: no one spawn may own a box the next
spawn runs, and the let could not drop it while a spawned body may still be
parked. When every capture is a non-pointer scalar (no `^mut` cell, no drop
instance, no inline C: `closure_env_spawn_copyable`, `src/compiler/emit_expr.c`),
a byte copy of the box is a whole, independent env, so each spawn now runs a
COPY it owns (`tur_async_owns_env`, dropped when the body settles) and the
let drops the original at its scope exit. The direct emitter's let marks such
a binding (`Binding.spawn_copy_closure`, `let_mark_spawn_owned`) only when
that is what makes its drop fire; the escape walk then reads a spawn of it as
no escape (`EX_ASYNC`, `binding_escapes_impl_x`, `src/compiler/emit_core.c`);
the spawn copies the box, header included, from the env struct the closure's
own emission names. Pinned by
`tests/fixtures/async-let-bound-body-env-copied-per-spawn` (leak-checked:
twice in sequence, from a `while`, spawned and called, two futures held at
once, the let exited while its body is parked, a `bool` body through the
typed spawn; 100 turns of each). `async-let-bound-body-env-kept`'s `twice`
and `in-while` take this path now; its `captured` still keeps the box.

**Checked 2026-11-28: a non-scalar result.** The first shape "What is left"
listed -- a capture whose drop releases something, under a NON-scalar result
-- was closed for the most part by
[sum-closure-payload-never-dropped](sum-closure-payload-never-dropped.md)'s
2026-11-07 narrowing: `async_spawn_owns_env` asks the same
`closure_env_drop_ok_under_scalar_result`, which admits a non-scalar result
when no tail value can view a capture (`closure_result_may_view_capture`).
An async body capturing a Drop value and returning a `cstr` literal drops
both; pinned by `tests/fixtures/async-drop-capturing-nonscalar-result-dropped`
(leak-checked, with the live count). The predicate is syntactic: a tail CALL
whose arguments name a capture -- `(size-of (peek w))` -- still keeps the
env, though `size-of` returns a literal.

**Narrowed a seventh time 2026-11-07: a let-bound lambda spawned more than
once, each spawn awaited where it is written.** `(let [body (fn [] ...)]
(+ (await (async body)) (await (async body))))` -- and the same from a
`while`, or a loop of calls -- kept its box (24 B a let): no one spawn may
drop a box the next spawn runs, and the let could not drop it either, since
a spawned body may still be running, parked, when the let exits. But
`(await (async body))` returns only once the body has settled (its future is
fulfilled when the body returns; a thread-backed body is joined first), so
that use is an INVOCATION of the local, as a direct call is, and nothing runs
the env afterwards. The escape walk reads it so now (`EX_AWAIT` over an
`EX_ASYNC` of the binding, `binding_escapes_impl`, `src/compiler/emit_core.c`),
and the let drops the box at its scope exit (`TUR_CLOSURE_DROP`) -- the reap
list, for a let the CPS backend lowers (`cps_closure_env_freeable`, which
`cps_let_mark_spawn_owned` now consults first, so a box that backend reaps is
never also handed to the spawn). A spawn NOT under an await is still an
escape: the body may be parked when the scope exits
(`async-let-bound-body-env-kept`'s `drive`). Pinned by
`tests/fixtures/async-let-bound-body-env-dropped-awaited` (leak-checked:
twice in sequence, from a `while`, a struct capture, a performing function
with a perform between the two spawns, a body that parks every turn, 200
spawns from a recursive loop, and main's own direct-style let).

**Narrowed a sixth time 2026-10-12: a let the CPS backend lowers.**
`(let [body (fn [] ...)] (await (async body)))` in a function that performs
leaked its box (32 B a spawn): the direct emitter's let marks such a binding
(`let_mark_spawn_owned`), but the CPS let never asked. It asks now
(`cps_let_mark_spawn_owned`, `src/passes/cps_ir.c`), per closure binding,
after proving that the scope following the box's construction -- the later
inits and the body -- can capture no continuation (no perform / handle /
shift / resume, no colored call), since a resume of one captured there could
re-run the spawn on the same box. Control BEFORE the construction (an earlier
binding, a perform around the let) re-runs the construction too, so it does
not disqualify, unlike the direct rule's blanket "no perform in the let"
(`let_sole_use_is_spawn_impl`'s `later_only`). Pinned by
`tests/fixtures/async-let-bound-body-env-dropped-cps` (leak-checked: a perform
before the let, in an earlier binding, a parking body, a struct capture, 100
spawns from a performing loop; passes the JIT harness).

**Narrowed a fifth time 2026-10-09: the future of an awaited fresh spawn is
freed too.** `(await (async ...))` names its `TurFuture` nowhere else, and
no stdlib call frees a raw spawn future (`future-free` is the typed
Promise/Future cell's), so every such expression leaked its 56 bytes
(`tur_future_new`, the calloc this report's measurements set aside as "the
program never frees"). The await owns that future now: the emitter marks it
at the await (`__tur_await_own`, `src/compiler/emit_module.c`; the direct
emitter's `EX_AWAIT` and the CPS `emit_await`, through a `fresh_fut` flag
`build_await` sets when the awaited expression is a spawn written there),
and whichever reader takes its value frees it right after --
`tur_await_future`, `__tur_await_value` on the CPS fast paths,
`__tur_await_body` when the shift finds it done, and the park's
`__tur_async_resume` (the value arrives as its argument; `tur_future_fulfill`,
its caller, touches the future no further). A thread-backed future is joined
before any reader reads. A future the program holds (`(let [f (async ...)]
...)`, the fixtures' `drive`) stays the program's. Pinned by
`tests/fixtures/await-fresh-spawn-future-freed` (leak-checked: the three
CPS await paths, a struct capture, a captureless body, a float payload, 200
spawns from a loop, and `main`'s direct-style awaits).

Found on the way, under `tur jit` and any hosted split-runtime build --
which on Linux is the DEFAULT cc path too (cc-path-preamble-split-plan;
`tests/run-leak-check.sh` forces `TUR_RUNTIME=source`, the one mode that
links no host runtime, which is why it never saw this): none of the env
drops this report records ever happened there. `tur jit` on
`async-capturing-body-env-dropped` reported 202 leaked blocks of 24 B where
the source-runtime path reports none. The spawn's ownership flag never reached
the runtime: `tur_async_owns_env` and `tur_async_direct_body` are
thread-locals the preamble declares with the same selector as the others,
but neither was in the split generator's TLS table
(`tools/gen-runtime-split.py`), which is what makes the RUNTIME half read a
thread-local through the host accessor (`src/runtime/tur_tls.c`). So the
hosted program wrote the accessor's slot and the runtime half read a native
thread-local of its own -- the exact mismatch the generator's comment
describes for `tur_current_fiber`. The same held for
`tur_async_direct_body`, which the await-depth refusal reads to place an
async body's root. Both rows are in the table now; `tur jit` on the async
fixtures reports no leak and the refusal fixture still refuses.

**Narrowed a fourth time 2026-10-09: a lambda bound to a local first.**
`(let [body (fn [] ... k ...)] (await (async body)))` leaked the box (32 B a
spawn): the let could not drop it -- the body may still be running, parked --
and the spawn owned nothing. When the local's only use is that one spawn
(every mention of the binding is the spawn's `fn_expr`: not under a `while`,
where a spawn per turn would each drop the same box; not inside a closure;
and no `perform` in the let, where a multi-shot resume could run the spawn
twice), the direct emitter's let marks it (`Binding.spawn_owns_env`,
`let_mark_spawn_owned`, `src/compiler/emit_expr.c`) and the spawn owns the
box as it does a lambda written at the spawn (`async_spawn_owns_env`).
Pinned by `tests/fixtures/async-let-bound-body-env-dropped` (leak-checked:
inline, parking, a struct capture, 200 spawns from a recursive loop) and
`async-let-bound-body-env-kept` (the same local spawned twice, from a
`while`, and from a lambda that captured it: kept, right answers). A let the
CPS backend lowers is not marked, so that shape still leaks there.

**Narrowed a third time 2026-10-09: the thread-backed spawn drops its box,
and a session-driving body qualifies.** `tur_async_thread_via` (a body that
drives a session endpoint runs on its own OS thread) owned nothing; it now
takes the same `tur_async_owns_env` flag, carries the box on its
`TurAsyncThreadArg`, and the thread drops it once the body has settled and
the future is written. The flag, and `tur_async_direct_body` beside it, are
thread-local now (`emit_rt_tls`, accessors in `src/runtime/tur_tls.c`): each
is set and read by one thread between a spawn site and its spawn, and a
thread-backed body spawning must not read another thread's. And the inline-C
test that kept such a body out -- `(let [[n r] (recv r)] ...)` holds the
session op's `tur_session_recv(__TUR_VAL_0__)` block -- asks the exact
question now: does an inline-C block NAME one of the closure's captures
(`closure_body_inline_c_touches_env`), which is the one way C gets an lvalue
into the box; a block with no captures cannot. The same test replaces the
whole-body one in the CPS local-closure predicates. Pinned by
`tests/fixtures/async-on-thread-body-env-dropped` (leak-checked: a typed
session body 50 times in a loop, and an untyped one);
`session-async-peer-on-thread` leaks only the four futures it never frees
(320 B in 8 allocations before, 224 B in 4 now).

**Narrowed again 2026-10-09: a box-only env is dropped, and the typed spawn
drops too.** An env whose drop glue frees the box alone is now owned by the
spawn (`closure_env_drop_frees_box_only`, `src/compiler/emit_core.c`): no rc
capture, no owned `^fat` closure capture, no Drop-instance capture, and no
inline C in the body (walked exactly, through `cps_visit_children`, where
`expr_subtree_has_inline_c` reads an `await` as possible inline C). A struct
capture is a copy in the box, so it qualifies. The typed spawn
(`tur_async_fiber_via`, a float / bool / pointer body) takes the same
ownership protocol as `tur_async_fiber_closure`; it owned nothing before.
`await-in-struct-capturing-async-body` is leak-checked now, and
`tests/fixtures/async-struct-capturing-body-env-dropped` pins inline and
parking struct-capturing bodies and a typed float body, 100 spawns of each
(11,312 B in 303 allocations before, 0 now).

**Narrowed 2026-10-09 (filed the same day): a shallow env is dropped.** A
fresh capturing lambda written at the spawn, whose env drop is shallow
(`closure_env_drop_is_shallow`: scalar captures, no inline C), is now owned by
the spawn. The emitter sets `tur_async_owns_env` before
`tur_async_fiber_closure`. A body that settles inline drops its box there; a
body that parks hands the box to the park (`TurAsyncPark.own_env`, carried
through each re-park), and `__tur_async_resume` drops it once the body
settles. Pinned by `tests/fixtures/async-capturing-body-env-dropped`
(leak-checked: inline, parking every turn, and 200 spawns in a loop -- 4848 B
in 202 allocations before, 0 now).

**What is left (2026-11-30, after the sixteenth narrowing):** a capture
whose drop glue releases something -- an owned `^fat` closure, a Drop
instance -- under a result that may view a capture: the capture itself, or a
value derived from it through a call that hands it to a parameter its result
may view (a bare return, inline C, a callee the walk cannot see), whether
directly in tail position or through a local, binder or constructor (an `rc` cannot be captured by an async body at all,
TUR-E0010) -- two lifts are written up for this: the capture itself moved
out wants [call-once-closures-missing](call-once-closures-missing.md), and
the cases that are only the walk's caution are
[closure-result-view-walk-gives-up-early](closure-result-view-walk-gives-up-early.md);
for a body that can PARK or runs on its own thread, a let-bound
lambda spawned more than once with some spawn not awaited whose Drop / owned
`^fat` capture a spawn result may view (a thread-backed one also when it
shares a `^mut` cell with another closure or captures one from an outer
let); an inline-C block in the body that names a capture (only a block the
compiler itself wrote can: see
[inline-c-cannot-vouch-for-captures-or-params](inline-c-cannot-vouch-for-captures-or-params.md),
which also carries the design for what a hand-written block and an inline-C
callee could say); a lambda handed to
a function that spawns its parameter WITHOUT awaiting it there
(`(defn spawn-it [f : (fn [] int)] : ptr<void> (async f))`) when that spawn
can park (the lambda may await), its result may view a capture, the
parameter is `^fat`, or the caller's let is one the CPS backend lowers: the
caller keeps the env, since no one holder outlives the others -- the callee
would have to take the parameter over, which is
[closure-stored-beyond-its-let-has-no-owner](closure-stored-beyond-its-let-has-no-owner.md)'s
fix direction 5; `async-fn-param-spawn-held`, known-leak; and a closure
spawned from a lambda that captured it when the closure came from a factory
call, is captured through an alias, or the capturing lambda outlives the let
(`async-captured-spawn-box-kept`, known-leak).

(Checked 2026-11-29: "a local captured by another lambda that spawns it" --
`async-let-bound-body-env-kept`'s `captured`, listed here until now -- is
not left, though not for the reason first written here. The let's escape
walk follows the capturing lambda `go` and walks its body, where `(async
body)` reads as no escape once `body` carries the per-spawn copy mark
(`spawn_copy_closure`, the eighth narrowing); so the let marks it and drops
the original at its exit. But `go` is a lifted function, emitted BEFORE the
enclosing function's let sets that mark, so its spawn never copied: it ran
the original box, which the let then freed. That was survivable only because
a body that can park is CPS-lowered and its entry copies the captures it
needs past a suspension into its own frame; a thread-backed body reads its
env for as long as it runs, and with the
[async-session-body-through-local-deadlocks](../archive/async-session-body-through-local-deadlocks.md)
fix routing such a spawn to a thread it was a heap-use-after-free. Fixed with
that report: a spawn of a CAPTURE of the current lambda whose env is box-only
runs a copy it owns, whatever the let decides (`emit_expr.c`, EX_ASYNC);
`async-session-body-through-local` pins it.)

**Narrowed 2026-11-06: a scalar result admits a capture whose drop releases
something.** `async_spawn_owns_env` (`src/compiler/emit_expr.c`) takes a
fresh lambda written at the spawn whose result is a plain scalar (an integer
of any width, a float, `bool`, unit) even when its env's glue releases a
Drop-instance or owned `^fat` capture: the result cannot point at either, so
the full glue runs when the body settles, as it would at a let-bound
closure's scope exit. Still refused: a shift receiver, an effect payload, and
a body whose inline C names a capture. Pinned by
`tests/fixtures/async-drop-capturing-body-env-dropped` (leak-checked; a
`Res` Drop value captured by inline and parking bodies, 100 spawns of each;
its live count was 202 at the end before, 0 now).

**Severity: low (was low-medium; a leak per spawn).** `(async (fn [] ... captured ...))`
mallocs the lambda's env box, hands it to `tur_async_fiber_closure`, and
nothing frees it afterwards: 32 bytes for a one-struct capture, every time the
spawn runs. A server that spawns a capturing task per request leaks one box
per request. Found 2026-10-09 while leak-checking
`tests/fixtures/await-in-struct-capturing-async-body`; it is independent of
the CPS work that fixture pins, since a body that never awaits leaks the same
way.

## Repro

```turmeric
(defstruct P [a : int b : int])
(defn main [] : nil
  (let [p (P 5 0)]
    (println (await (async (fn [] : int (+ (.a p) 1)))))))
```

Under `tests/run-leak-check.sh`'s flags (`-fsanitize=address`,
`detect_leaks=1`, `use_stacks=0:use_registers=0`):

```
Direct leak of 32 byte(s) in 1 object(s) allocated from:
    #1 ... in main__cps ...   <- the env box `malloc(sizeof(void *) + sizeof(struct __env_N))`
```

(The 56-byte `tur_future_new` leak in the same report was the future itself,
which this program could not free; since the fifth narrowing above the
await frees it. A program that holds its futures, like the fixtures'
`drive`, frees them itself and shows only the env.)

## Root cause

A capturing lambda passed to `async` is boxed as a fat closure
(`{ thunk, captures... }`) at the spawn site (`emit_expr.c`, EX_ASYNC, path
(a): `fn_expr->type.as.fn.boxed`). The spawn reads the thunk from slot 0 and
calls it with the box as its env. The same lambda let-bound and called
locally is dropped at scope exit (`TUR_CLOSURE_DROP`). The box handed to a
spawn is never dropped: not when the body settles inline, and not when a
parked body is resumed and settles later.

## Fix directions

- The spawn owns the box. Free it (through the closure's own header drop,
  for its captures' drop glue) when the body settles: after `fn` returns in
  `tur_async_fiber_closure` if the body did not park, otherwise when
  `__tur_async_resume` fulfills the outer future (the park record would carry
  the box).
- A thread-backed spawn (`tur_async_thread_via` with `__tur_async_call_box`)
  needs the same at the end of the thread's run.
- Check that nothing else holds the box. A lambda built once and spawned
  twice would be the case to rule out.
