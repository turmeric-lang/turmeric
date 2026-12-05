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

Each call leaks its closure (24 B). `get-v` and `alias-field` also leak the
`Box` field's box (16 B).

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

## What still leaks

Fixture `struct-field-closure-sum-kept` pins these, each still correct:

- the whole struct, or a copy of it, handed out (`get-v`, `copy-struct`);
- the field handed out through a `let` alias or an identity call
  (`alias-field`, `via-id`);
- a lambda that captures the struct or a sum local (`cap`, `held-cap`);
- a performing callee that takes the struct (`p1`, `p2`);
- a `match` on a `let` expression rather than a call,
  `(match (let [w ..] (.b w)) ..)`, which frees the box but not the closure;
- a function-typed field read out, `(.f w)` (`get-f`): the same gap in the
  fn-field pass (`elab_forms.c` `fnfield_resolve_ownership`).

One more, found while probing and not in a fixture: a struct temporary
read for another field, `(.n (V (E) 7))`, leaks the `Box` field's box (16 B).
Nothing binds the temporary.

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

## Root cause

The caller frees what a call returns only when the callee is known to return
it fresh: `fn_returns_fresh_sum_closure` (emit), `owned_returns_fresh_sum`
(the flag). Each is a walk over the callee's tail that knows constructors,
fresh callees, a `let` local returned whole and, on the emit side, a field of
a fresh struct local returned whole. A field of a struct returned by a call,
`(.b (get-v 10))`, is not a fresh source to the caller's `match`. Neither is
a value routed through an alias or an identity call.

## Fix directions

- A `match` on a field of a fresh struct call, `(match (.b (get-v 10)) ..)`,
  owns the struct when the callee returns it fresh
  (`struct_scp_let_freeable`'s freshness, asked of the callee's tail). It
  should free the matched field's closure after the arms, and the struct's
  other closure-sum fields and boxes.
- Let `struct_scp_handout_field` follow a `let` alias of the field to the
  value tail.
- Bind a struct temporary read for a field to a `let` of its own, as
  `elab_owned_hoist_fresh_field_src` does for containers under the flag, so
  the struct-local drop frees the fields the read does not take.
