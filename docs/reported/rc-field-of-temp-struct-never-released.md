# An `rc` field read off a struct a call returns is never released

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

## Root cause

A field read off a call's result, `(.n (wrap r))`, never binds the struct, so
nothing drops it. The closure-sum fields of such a temporary are handled by
binding it (`elab_bind_closure_sum_struct_temp`, `src/compiler/elab_owned.c`)
and letting the struct local's drop free the fields the callee built fresh
(`fn_returns_fresh_struct_field`); `rc` fields have no such route.

## Fix directions

- For a read of the rc field itself, the value is the struct's own count: hand
  it out as the read's value (the temporary's other rc fields released, this
  one not), rather than binding the temporary and treating the read as a view
  of it, which would release a count the value still needs if it is moved on.
- A struct with fields other than plain values and rc handles (a closure sum,
  a container) is left to the passes that own those.
