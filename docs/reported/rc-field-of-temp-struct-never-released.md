# An `rc` field read off a struct a call returns is never released

> Status: narrowed 2026-12-10. What is left: the OTHER rc fields of a
> temporary whose rc field is read, `(.p (two r))` on a struct with two rc
> fields, and a temporary with a field that is neither a plain value nor an
> rc handle.

**Severity: low (leak, one count per call).** Never a use-after-free: the
count is kept, not released. Flag-independent, compiled path. Filed
2026-12-05 while fixing
[rc-param-handed-back-or-kept-from-a-global](../archive/rc-param-handed-back-or-kept-from-a-global.md).

## Repro

```turmeric
(defstruct ^move Blob [tag : int])
(defstruct Hold [h : rc<Blob> n : int])
(def ^mut r : rc<Blob> (rc/of (make-struct Blob 7)))
(defn wrap [x : rc<Blob>] : Hold (Hold x 3))
(defn main [] : int
  (println (rc/strong-count (.h (wrap r))))         ; 2
  (println (rc/strong-count r))                     ; => 2, wants 1
  0)
```

The `Hold` that `(wrap ..)` returns is a temporary read for its `rc` field and
then forgotten; the field's count is never released. Both engines.

As filed, a read of a plain field, `(.n (wrap r))`, leaked the same way: for a
local's clone, `(.n (wrap (rc/clone a)))`, since before 2026-12-05; for a
global, since that day's call-site clone (before it the callee was handed the
global's own word, so releasing the temporary would have freed `r` under the
global). That half is fixed (below).

## What is fixed

`elab_bind_rc_struct_temp` (`src/compiler/elab_owned.c`) binds the temporary
of a plain field read, `(let [__st_N (wrap r)] (.n __st_N))`, and appends one
`(defer (rc/drop (.h __st_N)))` per rc field -- what an elaborated `let` of the
struct appends (byvalue-struct-field-leak, `src/compiler/elab_forms.c`). Both
engines, a CPS function, a constructor written in place, and a callee that
returns a global struct or hands back its parameter (fixture
`rc-field-of-temp-struct-released`). Only a struct whose other fields are plain
values.

A read of the rc field itself is fixed too (2026-12-10).
`elab_rc_field_of_owned_temp` (`src/compiler/elab_owned.c`) calls
`(.h (wrap r))` -- and the control hoist's `(let [__ctlhoist_N (wrap r)]
(.h __ctlhoist_N))`, which a unit with an effect makes of it, as the
interpreter's always is -- a FRESH rc (`elab_rc_operand_is_fresh`): the
temporary's own count, which the read hands out.  So `rc/strong-count` of
it releases that count after the read, and the clone-on-read of a `let`
init, a local's or global's `set!`, a field write and a `^mut` cell write is
skipped for it: they take the count over instead.  Before, `(let [v (.h
(wrap (rc/clone a)))] ..)` leaked one count compiled (the interpreter did
not).  Fixture `rc-field-of-temp-struct-rc-read`, both engines.

Still open: the read hands out ONE count, so a temporary with a second rc
field keeps that one's:

```turmeric
(defstruct Two [p : rc<Blob> q : rc<Blob>])
(defn two [x : rc<Blob>] : Two (Two (rc/clone x) x))
(let [v (.p (two (rc/clone a)))] ..)   ; q's count of a is kept
```

## Root cause

A field read off a call's result, `(.n (wrap r))`, never binds the struct, so
nothing drops it. The closure-sum fields of such a temporary are handled by
binding it (`elab_bind_closure_sum_struct_temp`, `src/compiler/elab_owned.c`)
and letting the struct local's drop free the fields the callee built fresh
(`fn_returns_fresh_struct_field`); `rc` fields have no such route.

## Fix directions

- For the second rc field: bind the temporary, hand the read field's count
  out as the value and append a drop of each OTHER rc field -- what the
  plain-field route does for all of them.
- A struct with fields other than plain values and rc handles (a closure sum,
  a container) is left to the passes that own those.
