# A closure field of a struct temporary is never freed

> Status: resolved 2026-12-11, the day it was filed (fixture
> `fnfield-of-temp-struct-released`, leak-checked).

**Severity: low (leak, one closure env per call).** Found 2026-12-11 closing
[rc-field-of-temp-struct-never-released](../archive/rc-field-of-temp-struct-never-released.md).
Compiled path.

## Repro

```turmeric
(defstruct Fx [f : (fn [int] int) n : int])
(defn mk [k : int] : Fx (Fx (fn [y : int] : int (+ y k)) 3))
(defn main [] : int
  (println (.n (mk 4)))      ; LSan: 24 B leaked, the closure env
  0)
```

The same read through a named local, `(let [m (mk 4)] (.n m))`, is clean.
A struct that holds rc fields beside the closure, `(defstruct Mix [h :
rc<Blob> f : (fn [int] int) n : int])`, leaks the closure AND keeps the rc
counts for `(.n (mk ..))` and `(.h (mk ..))`: `elab_bind_rc_struct_temp`
(`src/compiler/elab_owned.c`) only binds a temporary whose other fields are
plain values or rc handles.

## Root cause

A field read off a call's result never binds the struct, so nothing drops its
closure field. `elab_bind_rc_struct_temp` and
`elab_bind_closure_sum_struct_temp` bind the rc and closure-sum shapes; a bare
`fn` field has no such route.

## Fix

- `elab_bind_fnfield_struct_temp` (`src/compiler/elab_owned.c`, called beside
  `elab_bind_rc_struct_temp` in `elab_typeclasses.c`) binds the temporary of a
  plain field read, `(let [__fst_N (mk 4)] (.n __fst_N))`, and hands the temp
  to `elab_fnfield_own_arg_temp` -- the owner a call argument's temp is. The
  end-of-program walk frees the closures when the init built them fresh, so a
  callee returning a global struct is left alone. Compiled only; the
  interpreter never frees a closure.
- `elab_bind_rc_struct_temp` accepts `fn` fields beside its rc fields and makes
  the temp their owner the same way, a read of an rc field included when the
  rc's pointee is plain data (`ov_rc_of_plain`). Its ownership walk is handed
  the `let` without the rc drop defers: each captures the temp to read an rc
  field at scope exit, which the walk would take for the closures leaving.
