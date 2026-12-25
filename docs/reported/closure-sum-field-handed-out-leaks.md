# A closure handed out of a struct local by any route but the let's value leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/closure-sum-field-handed-out-leaks.0.tur` runs clean with no flag, runs clean with `owned-containers` and runs clean with `owned-sig`. Of the 25 fixtures this report names, built with `owned-sig` and none of their own flags: 14 run clean, 2 leak, 9 are refused. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh closure-sum-field-handed-out-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

**Severity: low (leak, 24-40 B per call).** Never a use-after-free: nothing
frees the closure, so every copy stays valid.

Flag-independent, except for one refusal at the end. Measured on
`claude/friendly-cannon-u0go5s`, 2026-12-05.

## Repro

```turmeric
(defdata Box (B (fn [int] int)) (E))
(defstruct V [b : Box n : int])
(defstruct F [f : (fn [int] int) n : int])
(defn get-v [k : int] : V
  (let [w (V (B (fn [x : int] : int (* x k))) 3)] w))
(defn alias-field [k : int] : Box
  (let [w (V (B (fn [x : int] : int (+ x k))) 3) x (.b w)] x))
(defn get-f [k : int] : (fn [int] int)
  (let [w (F (fn [x : int] : int (- x k)) 3)] (.f w)))
(defn main [] : int
  (println (match (.b (get-v 10)) (B h) (h 2) (E) 0))
  (println (match (alias-field 10) (B h) (h 3) (E) 0))
  (println ((get-f 10) 3))
  0)
```

All three lines are freed since 2026-12-05 (below). `alias-field` leaked the
closure and the `Box` field's box (40 B) before, and `get-f` its closure (24 B).

## What is freed already

- Inside the function: a struct local whose closure-sum fields stay in the
  `let` is freed (struct-field-closure-sum-never-dropped, archived).
- A sum local handed out whole, `(let [o (B (fn ..))] o)`, is fresh to its
  caller, so the caller's `match` frees it (`sum-closure-let-returned-freed`).
  Under `--enable=owned-containers` a `^mut` global or a Vec takes it, when
  the local is named nowhere else (`owned-closure-sum-let-returned`).
- A field handed out as the let's value, `(let [w (V (B (fn ..)) 3)] (.b w))`,
  is fresh to the caller too. The local frees its other closure-sum fields,
  and the handed-out field's box once the value is copied out of it
  (`struct_scp_handout_field`, `src/compiler/emit_expr.c`).
- A field handed out through a `let` local of its own, `(let [w (V (B (fn
  ..)) 3) x (.b w)] x)`, or through a `let` that is the body's value, `(let
  [w ..] (let [y (.b w)] y))`, since 2026-12-05. The local is bound to the
  field read, and named elsewhere only the way a sum local may be without
  letting its closure out (matched with its binders only invoked, lent to a
  `^borrow` reader), so the field goes out with the value exactly as `(.b
  w)` there would (`struct_scp_alias_read`, `src/compiler/emit_expr.c`).
  Under `--enable=owned-containers`, `(set! keep (alias-field 30))` and
  `(vec-push! xs (alias-field 3))` take it when the alias is named by nothing
  but the value (`ov_csum_let_field_returned`). Fixture
  `struct-field-closure-sum-alias-freed` (leak-checked). Since 2026-12-05 the
  flag also takes an alias, or a sum local handed out whole, that is read
  first -- matched with its binders only called, or lent to a `^borrow`
  reader -- as the emitter does (`ov_csum_local_only_lent`, the same lend walk
  a closure local gets). It was refused with TUR-E0719. A read that keeps the
  closure -- a binder stored in a global, a lambda capturing the local -- is
  still refused. Fixtures `owned-closure-sum-local-lent-then-handed-out`
  (leak-checked) and `errors/owned-closure-sum-local-binder-kept-then-handed-out`.
- A field read off a struct a call returns, `(match (.b (get-v 10)) ..)`,
  and a struct local bound to such a call, `(let [w (get-v 10)] ..)`, since
  2026-12-05. The read binds its struct to a temporary,
  `(let [__st_N (get-v 10)] (.b __st_N))`
  (`elab_bind_closure_sum_struct_temp`, `src/compiler/elab_owned.c`), and a
  `match` on it moves inside that binding. The struct local's drop then frees
  the fields when the callee returns a struct whose field it built fresh
  (`fn_returns_fresh_struct_field`, `src/compiler/emit_expr.c`): through a
  constructor, a let local returned whole, `if`/`match` arms, a wrapper
  call, or a field read of its own (`(defn fld [k : int] : Box (.b (get-v
  k)))`). A temporary read for another field, `(.n (V (E) 7))`, frees the
  `Box` it drops. Fixtures `struct-field-closure-sum-from-call-freed`,
  `cps-struct-field-closure-sum-from-call-freed`, and the negative
  `struct-field-closure-sum-from-call-kept` (a struct read off a global,
  handed back from a parameter, or stored by `set!` stays live).

Since 2026-12-13 a value handed out through another name, or past a lambda
that only reads it, is fresh to the caller too: a copy of the struct, `(let
[w (V ..) w2 w] w2)`; an alias of a sum local, `(let [o (B ..) p o] p)`; an
alias of the field's alias, `(let [w .. x (.b w) z x] z)`; and a sum local
handed out whole after a lambda the `let` only calls captured it, or an
alias of it was matched (`held-cap`). So is one handed out through an
identity call, `(id-box (.b w))` (`via-id`), `(id-box o)` or `(id-box (B (fn
..)))`: a statically known callee whose body is one of its parameters hands
back what was passed there (`scp_identity_call_arg`), so each fresh-return
walk asks that argument instead. The fresh-return walks follow a `let`
alias back to the local it names when nothing else names that local
(`sum_let_alias_source`, read by `sum_let_binding_returned`,
`struct_tail_field_fresh` and `struct_scp_alias_read`,
`src/compiler/emit_expr.c`), and `sum_let_binding_returned` admits a
capturing lambda or an alias as the scope-exit drop does
(`scp_capturing_lambda_confined`, `scp_alias_binding_confined`). A move-only
sum or struct cannot be named again once the alias takes it, so the alias
shapes have no must-keep twin to get wrong. Fixture
`closure-sum-handed-out-through-alias-freed` (leak-checked, both flag arms;
12216 B in 578 allocations before, 0 now).

Since 2026-12-13 a lambda that is its `let`'s value and captures a
sum-of-closures local, or a struct local with closure-sum fields (`cap`),
owns it: `(let [w (W (Some (fn ..)) 3)] (fn [y] (match (.b w) (Some h) (h
y) (None) 0)))`. The local's scope drop stands down for a capture that
escapes, and the env's glue freed the env box alone, so the closure leaked on
every call. Now, when the local is built fresh, is named nowhere else in its
`let`, and the lambda's body keeps nothing of it (it matches it and only
calls the binders), the env's drop glue drops the closures
(`emit_scp_env_owned`, `emit_owned_capture_release_scp`,
`src/compiler/emit_expr.c`). The elaborator records the candidate
(`fnfield_decide_capture`, `src/compiler/elab_forms.c`); the emitter decides
once, because only then are the payload closures' effect rows known (a
closure that can suspend is not taken), and the env's glue and the local's
drop read the same answer. A struct whose closure sits in a sum field and has
no `fn` field of its own, `(defstruct V [b : Box n : int])`, goes this way
too: the fnfield owner's release drops `fn` fields alone, so it took `V`'s
closure and dropped nothing. Not where a continuation can resume twice.
Fixtures `closure-sum-captured-by-returned-lambda-freed` (leak-checked, both
flag arms; 6008 B in 264 allocations before, 0 now) and
`closure-sum-captured-by-returned-lambda-kept`: the lambda hands the local or
its field out, the local is also stored, its init is a parameter, or the body
stores a binder.

Since 2026-12-13 a function whose tail is a `match` on a local it built in
place -- a sum, or a struct's closure-sum field (`get-fn`), `(let [w (V (B
(fn ..)) 3)] (match (.b w) (B h) h (E) (fn [x] x)))` -- returns a fresh
closure when each arm that can run answers its payload binder or a lambda of
its own: the arm hands out the lambda the constructor made, which nothing
else holds. The elaborator stamps the function fresh-closure-returning
(`fn_tail_match_hands_out_payload`, `src/compiler/elab_fns.c`), so the caller
frees the result as it frees a factory's, through the closure header (a
captureless arm's static box is a no-op there). Only when the local is named
nowhere but the scrutinee, when everything between the constructor and the
match is pure -- a call there could suspend, and a continuation resumed twice
would hand the same closure out twice -- and when the payload lambda's
captures and result are scalar. The struct local frees the field's box the
match copied the value out of, and drops its other fields
(`struct_scp_match_handout_field`, `src/compiler/emit_expr.c`). Fixtures
`closure-handed-out-of-match-on-fresh-local-freed` (leak-checked, both flag
arms; 4872 B in 231 allocations before, 0 now) and
`closure-handed-out-of-match-on-fresh-local-kept`: the local named again, an
arm that stores the binder, has a guard or answers a lambda over it, a
parameter, a binder that escapes from a later binding (its `get-after-call`,
a call between constructor and match, is stamped since 2026-12-13, below).

## What still leaks

Fixture `struct-field-closure-sum-kept` pins these, each still correct.
Measured 2026-12-13, only `p1` leaks there:

- a struct handed back from a parameter;
- the field handed out through an alias a lambda captures, or a local whose
  struct field is read twice (`x (.b w) y (.b w)`), or through a callee that
  does anything but return its parameter;
- a lambda that captures the struct and is bound by its `let` rather than
  being its value, when it escapes from a later binding;
- a performing function that hands the field's closure out (`p1`);
- a `match` on a `let` expression rather than a call,
  `(match (let [w ..] (.b w)) ..)`, which freed the box but not the closure.
  **Fixed 2026-12-14:** such a match is moved inside its `let`, `(let [w ..]
  (match (.b w) ..))`, so the arms are uses the `let`'s own frees see
  (`match_let_scrutinee_inward`, `src/compiler/elab_structs.c`; fixture
  `match-on-let-scrutinee-freed`, leak-checked). Not when an arm names a
  local of that `let` -- it would shadow an outer one -- or calls a user
  macro: `match-on-let-scrutinee-shadow-kept` still leaks the lambda;
- a function-typed field read out, `(.f w)`, when the struct local is named
  anywhere else in its `let` but for a plain scalar field read or a call
  through one of its closure fields. **Fixed 2026-12-14:** `(do (println
  (.n w)) (.f w))` and `(let [w .. a ((.f w) 1)] (.g w))` hand out a fresh
  closure too (`elab_fnfield_handout_mentions`, `src/compiler/elab_forms.c`),
  and the other closure fields of a struct of lambdas one of whose closures
  is handed out -- `(let [w (F2 (fn ..) (fn ..))] (.g w))` leaked `f` -- are
  freed by the struct's scope, a part drop that leaves the field going out
  (`fnfield_tail_handout_field`; fixture
  `struct-closure-field-handed-out-siblings-freed`, leak-checked, 3456 B in
  144 allocations before). The one-mention shape, `get-f`,
  is freed since 2026-12-05: the read is the lambda's env handed on, so the
  function returns a fresh closure (`returns_fresh_closure`,
  `src/compiler/elab_fns.c`) and the caller frees it as it frees a lambda a
  factory returns. Under `--enable=owned-containers` a `^mut` fn global, a
  consuming parameter and a Vec take it (they refused it with TUR-E0719).
  Fixtures `struct-closure-field-handed-out-freed` and
  `owned-closure-field-handed-out-taken` (both leak-checked).

A field built from a sibling local the constructor alone names, `(let [o (B
(fn ..)) w (V o 3)] ..)`, is freed like one built in place
(`struct_scp_sibling_arg`; fixture `struct-field-closure-sum-sibling-local-freed`).

A struct local lent whole to a callee that only reads its closure-sum fields,
`(let [w (W (Some (fn ..)) 3)] (usew w))`, is freed since 2026-12-13, on both
paths and with a performing callee (`p2`) too. The bare use of the struct
read as an escape. Now a call whose parameter is the same struct, by value,
asks the callee's body the same escape question rooted at that parameter
(`fn_param_keeps_no_struct_closure`, `src/compiler/emit_expr.c`): matching a
field and only calling the binder keeps nothing, and handing the struct on
asks the next callee. The direct path wants a callee that cannot suspend; the
CPS entry-boundary reap takes one that performs, as it does for a sum handed
to a performing callee (cps-closure-sum-across-signature-leaks). A callee that
stores a binder, hands the field back or captures the struct keeps it.
Fixture `struct-closure-sum-lent-to-reader-freed` (leak-checked, both flag
arms).

Under `--enable=owned-containers`, `(set! keep (kc 30))` and
`(vec-push! xs (kc 3))` take the field a function hands out,
`(defn kc [k : int] : Box (let [w (V (B ..) 3)] (.b w)))`, since 2026-12-05
(`ov_csum_let_field_returned`, `src/compiler/elab_owned.c`; fixture
`owned-closure-sum-field-handed-out`). The struct local may also be read for a
scalar field, or built over a sibling local the constructor alone names. A
field built from a global, or a local named anywhere else, is still refused.
Since 2026-12-05 a field read off a struct a call returns is taken too,
`(set! keep (.b (get-v 10)))` and `(vec-push! xs (.b (get-v 3)))`, when the
callee builds that field fresh and hands the struct out: the per-function fact
`owned_csum_fields_fresh` (constructor, a let local returned whole, if/match
arms, a wrapper call), read by `ov_csum_fresh`'s field case. A struct read off
a global, one a callee hands back from its parameter, or a let local whose
field is read again stays refused (fixtures
`owned-closure-sum-field-from-call-taken` and
`errors/owned-closure-sum-field-from-call-not-fresh`, both engines).

A sum local of more than one closure whose tail `match` hands one binder
out, `(let [o (T2 (fn ..) (fn ..))] (match o (T2 f g) g (T0) ..))`
(`get-second`), frees the others since 2026-12-13. The caller freed `g`, but
the local's drop stood down because a binder left, so `f` had no owner (24 B
a call). The local now drops the live arm's closures except the field the
match copied out (`sum_scp_match_handout`, `src/compiler/emit_expr.c`). That
needs four things:

- the init is a constructor over closures the drop may free;
- the scrutinee is the only place the local is named;
- no arm has a guard or binds the whole value;
- every binder an arm does not hand out is only invoked there.

A named function's box beside the lambda, `(R2 (fn ..) inc1)`, also no
longer stops the caller from freeing what goes out (`fn_tail_arg_pure`,
`src/compiler/elab_fns.c`). Fixtures
`closure-sum-sibling-of-handed-out-binder-freed` (leak-checked, both flag
arms; 1608 B in 67 allocations before) and
`closure-sum-sibling-of-handed-out-binder-kept` (leak-checked; marked
known-leak for what still leaks, below).

The same `match` as the init of an outer `let`'s local, `(let [h (let [o
(T2 (fn ..) (fn ..))] (match o (T2 f g) g (T0) ..))] (h 3))` (`get-local`),
is freed by that local since 2026-12-13. `h` was no closure literal and no
fresh call, so its `let` never freed it (24 B a call). The init is now asked
the question `returns_fresh_closure` asks of a function body
(`fn_tail_match_hands_out_payload`, exported as
`elab_tail_match_hands_out_payload`), and `let_binding_env_freeable`
(`src/compiler/emit_expr.c`) drops `h` through the closure header at scope
exit when nothing takes it on: the arm that ran handed out the lambda the
constructor made, which the sum local never drops, or a captureless lambda's
static box, whose glue keeps it. The freed fixture gained `get-local`, a
`T0` arm taken, and a second binding beside `h` (552 B in 23 allocations
with the `get-second` change alone, 0 now, both flag arms).

That local returned as the function's value, `(let [h (let [o ..] (match o
..))] h)` (`get-local-return`), stamps the function fresh-closure-returning
since 2026-12-13, so the caller frees it. `fn_tail_match_hands_out_payload`
follows a value that is a `let` local to its init when the value is the
local's only mention and everything evaluated after its binding is pure
(`fn_tail_path_pure_after`), as for the steps after the constructor. A
local a stored lambda also captures (`local-return-captured`) is not
stamped; it is in the kept fixture.

Since 2026-12-13 those steps need not be pure, only unable to suspend:
`get-after-call`, a `println` between the constructor and the match, and
`get-local-return-after`, a `println` before the local is returned, are
stamped, and so is a step that calls a function that prints, or a
constructor argument that prints while it builds the other field. The
worry the purity test stood for is a continuation resumed twice, which
would hand one lambda out twice; nothing that cannot suspend captures one
(`fn_tail_may_suspend`, `src/compiler/elab_fns.c`). It is stricter than
the CPS coloring: a perform, shift, reset, handler, resume, call/cc, yield
or await anywhere in the step, a lambda's body included; a call through a
value; a function value or an `any` handed to a builtin or a C function;
inline C (`#lang r7rs`'s call/cc re-enters by copying the stack); or a
callee whose body may, followed by name. A function that performs and
returns a closure compiles since 2026-12-25
([cps-performing-fn-returning-fn-value-refused](../archive/cps-performing-fn-returning-fn-value-refused.md)),
and `tests/fixtures/cps-performing-fn-returns-fn-value` resumes one twice:
each shot is handed an env of its own, and none is freed. A sum local
matched into a binder or a lambda after a perform is still refused
([cps-join-of-capturing-lambdas-refused](cps-join-of-capturing-lambdas-refused.md)).

Since 2026-12-13 an arm may also run statements before the binder it
answers: `(do (println (f 1)) g)` (`get-call-first`), `(do (println (g 0))
g)` (`get-call-self`), `(match (.b w) (B h) (do (println "fld") h) ..)`
(`get-fld-print`), and `(do (set! keep f) g)`, the kept fixture's
`get-stash`, which leaked what it returned. Each statement must be unable to
suspend, by the same walk, which reads a call of a binder as a call of the
lambda the constructor put there, and must not let the binder it hands out
escape (`fn_tail_arm_stmt_ok`, `src/compiler/elab_fns.c`). The sum local's
sibling drop looks through the `do` to the binder (`sum_scp_match_handout`),
and its escape test over the whole arm keeps a sibling the arm stores. Under
`--enable=owned-containers` a `set!` in the arm is wrapped in
`tur-owned-place-replace`, which the walk lets by: the owned bookkeeping
frees or parks the word it is handed and never calls it.

A call of such a function in a self-tail loop, `((mk i inc) 1)` or `(let [g
(mk i inc)] (g 1))`, is freed on the CPS path since 2026-12-13. A callee
whose body calls a closure value is not delegated whole: the call lowers to
a cps->direct tail call into a local join whose parameter is the binder (the
elaborator's `__call_head` local for the first), and nothing reaped the
fresh closure it landed there -- 24 B a turn. `cps_bind_let_init`
(`src/passes/cps_ir.c`) now asks the question `cps_fresh_call_env_freeable`
asks of a delegated call, without the delegation test, and marks the join;
its landing pad registers the closure on the entry's reap list and, when
every use is a call, frees it at the loop's backedge, as letraw's `reap_env`
does (`src/compiler/emit_cps_ir.c`). Fixture
`closure-fresh-call-head-in-cps-loop-freed` (leak-checked, both flag arms;
7200 B in 300 allocations before, 0 now): a call head, a `let` local, a
loop that performs (reaped when the entry returns) and one that stores the
closure, which stays callable.

## Root cause

The caller frees what a call returns only when the callee is known to return
it fresh: `fn_returns_fresh_sum_closure` (emit), `owned_returns_fresh_sum`
(the flag). Each is a walk over the callee's tail that knows constructors,
fresh callees, a `let` local returned whole and, on the emit side, a field of
a fresh struct local returned whole; for a struct's field,
`fn_returns_fresh_struct_field` (emit). A value routed through an alias or an
identity call is not a fresh source to the caller.

## Fix directions

Fixture `closure-sum-sibling-of-handed-out-binder-kept` (known-leak) pins
what is left of the `get-second` / `get-local` family, each still correct:

- A function whose tail `match` arm answers a lambda over its binders
  (`get-wrap`) or matches an alias of the local (`get-alias`) is not
  stamped, so its caller never frees what it returns.
- An outer `let` local that hands the closure on -- to a second name or a
  lambda's capture -- or lives in a function that performs. The CPS path's
  let release admits a lambda or a fresh call (`cps_fresh_call_env_freeable`,
  `src/passes/cps_ir.c`), not this init; its reap at the entry's exit could
  take it the same way.
