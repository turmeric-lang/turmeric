# A closure handed out of a struct local by any route but the let's value leaks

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

Each call to `get-f` leaks its closure (24 B). `get-v`'s and `alias-field`'s
lines are freed since 2026-12-05 (below); `alias-field` leaked the closure and
the `Box` field's box (40 B) before.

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
  `struct-field-closure-sum-alias-freed` (leak-checked).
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

## What still leaks

Fixture `struct-field-closure-sum-kept` pins these, each still correct:

- a copy of the struct handed out through a `let` alias (`copy-struct`,
  `(let [w (V ..) w2 w] w2)`), or a struct handed back from a parameter;
- the field handed out through an identity call (`via-id`), an alias of
  an alias (`(let [w .. x (.b w) z x] z)`), an alias a lambda captures, or a
  local whose struct field is read twice (`x (.b w) y (.b w)`). Under the
  flag, an alias read before the value (matched first) is still refused as
  the new value of an owning global or the element of a push (TUR-E0719):
  the flag's walk counts every mention, the emitter's vouches for reads;
- a lambda that captures the struct or a sum local (`cap`, `held-cap`);
- a performing callee that takes the struct (`p1`, `p2`);
- a `match` on a `let` expression rather than a call,
  `(match (let [w ..] (.b w)) ..)`, which frees the box but not the closure;
- a function-typed field read out, `(.f w)` (`get-f`): the same gap in the
  fn-field pass (`elab_forms.c` `fnfield_resolve_ownership`).

A field built from a sibling local the constructor alone names, `(let [o (B
(fn ..)) w (V o 3)] ..)`, is freed like one built in place
(`struct_scp_sibling_arg`; fixture `struct-field-closure-sum-sibling-local-freed`).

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

## Root cause

The caller frees what a call returns only when the callee is known to return
it fresh: `fn_returns_fresh_sum_closure` (emit), `owned_returns_fresh_sum`
(the flag). Each is a walk over the callee's tail that knows constructors,
fresh callees, a `let` local returned whole and, on the emit side, a field of
a fresh struct local returned whole; for a struct's field,
`fn_returns_fresh_struct_field` (emit). A value routed through an alias or an
identity call is not a fresh source to the caller.

## Fix directions

- Let `struct_scp_handout_field` and `struct_tail_field_fresh` follow a
  `let` alias of the whole struct to the value tail, as they now follow one
  of the field.
