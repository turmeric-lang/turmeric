# `(some (none))` as an argument is refused: its inner variable is never grounded

> Status: resolved 2026-12-06. Fixture: `nested-open-ctor-arg-grounded`.

**Severity: low (a false TUR-E0001; an ascription works around it).** Found
2026-12-03 while probing owned-containers takes.

## Repro

```turmeric
(defn f [x : (Option (Option int))] : int 1)
(defn main [] : int
  (println (f (some (none))))
  0)
```

```
error [TUR-E0001]: function 'f' arg 1: expected (Option (Option int)), got (Option (Option A))
```

`(vec-push! v (some (none)))` into a `(Vec (Option (Option int)))` fails the
same way. A bare `(none)` argument is grounded from its parameter (the
nullary-generic block in elab_call.c, and
`bare-nullary-ctor-arg-under-tyvar-param-refused`), but a nullary call nested
inside another generic call's argument is not: `some`'s result keeps the
inner call's open `A`.

Workaround: ascribe the inner call, `(some (:: (none) (Option int)))`.

## Fix directions

Ground a free poly argument whose type is an application with an open named
variable against the parameter's instantiated type, recursively: unify,
record the substitution on the inner call (so emit monomorphizes it), and
retype the outer call. The open-first block in elab_call.c
(`w2_arg_is_free_poly_call`) is the place; today it only takes a call whose
own result is the open application.

## Fix

Fixed with [set-bang-nested-open-constructor-refused](set-bang-nested-open-constructor-refused.md),
in `elab_call_fn_inner`'s argument loop (`src/compiler/elab_call.c`), not in
the open-first block:

- `arg_form_is_ctor_call_of` (the push of a parameter's ADT application onto
  a bare constructor argument) takes a constructor FUNCTION too -- a
  `^construct` global such as `some` whose declared result applies the ADT
  (`arg_form_ctor_adt`).
- A constructor argument at a parameter that is a bare type variable, `A` of
  `vec-push!`, gets that variable as the earlier arguments bind it, `(Option
  (Option int))`.
- A constructor (or constructor function) elaborated under a ground expected
  type hands each argument that is a form its field's type, instantiated from
  the expected type, so `(none)` is built at `(Option int)`.
