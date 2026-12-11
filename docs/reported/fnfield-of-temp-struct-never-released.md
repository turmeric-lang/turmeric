# A closure field of a struct temporary is never freed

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

## Fix directions

- Bind the temporary as those two do and let the struct local's drop free the
  closure, when the callee builds the closure fresh (the emitter's proof for a
  named local, whatever makes `(let [m (mk 4)] ..)` clean).
- Then let `elab_bind_rc_struct_temp` accept a `fn` field beside its rc
  fields.
