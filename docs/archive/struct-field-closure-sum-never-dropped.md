# A struct local's field of a closure sum is never dropped

> **RESOLVED 2026-12-05** for a struct local whose constructor builds the
> field fresh and whose every use keeps nothing of it. The direct emitter
> (`src/compiler/emit_expr.c`) asks the sum-local question once per field:
> `struct_scp_field_mask` names each field whose type is a sum of closures,
> whether stored inline (`(Option (fn ..))` in a by-value product) or behind a
> `defdata` field's one-word box (`CtorField.erased_adt`).
> `struct_scp_let_freeable` admits the local when each such constructor
> argument is fresh. That covers an effect unit's hoisted call argument too,
> and a re-pack box. It also needs every use to be a field read, a match whose
> binders are only called, or a tag predicate. `struct_scp_drop_walk` frees it
> tag-dispatched at the `let`'s exit, the box after the closures. The CPS
> backend reaches the same walk through `emit_sum_closure_payload_reap`; there
> a boxed field's box goes on the reap list, unless a region owns it. Fixture
> `struct-field-closure-sum-freed` is leak-checked and includes multi-shot
> resumes. A struct, field, alias or copy that LEAVES the `let` is left alone,
> and so still leaks; fixture `struct-field-closure-sum-kept` covers those, and
> [closure-sum-field-handed-out-leaks](../reported/closure-sum-field-handed-out-leaks.md)
> carries them.

**Severity: low (leak, 24-40 B per call).** Never a use-after-free: nothing
frees the closure, so every copy stays valid.

Flag-independent, and the same on the direct and the CPS paths. Measured on
`claude/friendly-cannon-u0go5s`, 2026-12-05.

## Repro

```turmeric
(defdata Box (B (fn [int] int)) (E))
(defstruct V [b : Box n : int])
(defstruct W [b : (Option (fn [int] int)) n : int])
(defn r1 [k : int] : int
  (let [w (V (B (fn [x : int] : int (+ x k))) 3)]
    (match (.b w) (B h) (h 2) (E) 0)))
(defn r2 [k : int] : int
  (let [w (W (Some (fn [x : int] : int (+ x k))) 3)]
    (match (.b w) (Some h) (h 2) (None) 0)))
(defn main [] : int
  (println (r1 10))
  (println (r2 10))
  0)
```

Each call leaks the closure's env (24 B). `r1` also leaks the box the `Box`
field is stored in (16 B). The same holds when `w` is only read for `.n`, and
when the field is matched without calling the closure.

A struct with a plain closure field, `(defstruct F [f : (fn [int] int) n : int])`,
is freed: `(let [w (F (fn ..) 3)] ((.f w) 2))` is leak-clean.

## Root cause

A by-value struct local's closures are freed at scope exit only through the
fn-field ownership pass in `elab_forms.c`: `elab_fnfield_note_let`,
`fnfield_resolve_ownership`, and `Binding.drops_fn_fields` /
`drops_fn_fields_reaped`, which the direct emitter reads as
`drop_fnfields_<T>(&o)` and the CPS backend as `emit_fnfield_reap`. Every
step of it is keyed on `elab_type_owns_boxed_fnfield` /
`elab_field_is_boxed_fnfield`, which name a field whose type is a function
type. A field of a sum whose constructors hold closures is not one, so the
struct has no owner at all. The emitted `r1` builds `w`, matches `(.b w)`
through the field's box, and returns.

## Fix directions

- Let the fn-field pass count a field of a by-value sum of closures
  (`byval_fnfield_only_product`'s shape: closures as the only owning fields,
  any number of constructors) as an owned closure field. Free it by tag:
  read the field's box, dispatch on the tag, and drop the live constructor's
  closures, then free the box for a `defdata` field.
- The escape walks (`fnfield_struct_escapes`, `fnfield_struct_escapes_reaped`)
  already decide whether a copy of the struct leaves the `let`. A match binder
  of the field that is only invoked is a read, as it is for a sum local
  (`emit_sum_let_closure_reap`).
