# A struct temporary with an owning field, passed by value, leaks the field

**Narrowed 2026-12-11 (the same day): the filed repro is fixed.** A fresh
struct temporary (a constructor, a Turmeric function's result) handed to a
slot the callee only reads is bound around the call and its fields freed
after it, as a fresh bare `rc` operand already was
(`elab_rc_release_fresh_operand`, `elab_call.c`). Fixture
`struct-temporary-with-owning-field-arg-released` (leak-checked). **Left:**
the same temporary handed to a callee that may perform (the `let` would sit
inside the `handle` that answers it, where a `^multishot` resume runs its
release once per run, so it keeps the leak), and the escaping-lambda shape
below.

**Severity: low (leak, one box per call).** Filed 2026-12-11 while fixing
[ref-field-moved-out-of-struct-local-freed-twice](../archive/ref-field-moved-out-of-struct-local-freed-twice.md).

## Repro

```turmeric
(defstruct Hold [n : int r : ref<int>])
(defn straight [h : Hold] : int
  (+ (.n h) (deref (.r h))))
(defn main [] : int
  (println (straight (Hold 1 (ref 100))))
  0)
```

Prints `101`; LeakSanitizer reports the 8-byte box.

## Root cause

A callee frees no by-value parameter's owning fields. A caller's LOCAL handed
to a slot the callee only reads is lent (`rc_read_param_mask`, the lend beside
the bare-`rc` one in `elab_call.c`), and its own scope exit frees the field.
A temporary has no scope: nothing frees it.

## The same leak, second shape: a struct an escaping lambda captures

```turmeric
(defn mk-reader [] : (fn [] int)
  (let [h (Hold 1 (ref 200))]
    (fn [] : int (deref (.r h)))))
```

The `let` used to free the box while the lambda's copy still read it (a
heap use-after-free, `ref` and `rc` fields alike). Since 2026-12-11 a struct
local captured by a lambda that may outlive its `let`
(`elab_byval_capture_escapes`, `elab_forms.c`) keeps its fields, and nothing
frees them: the closure env copies the struct shallowly and its drop does
not release the struct's fields. Fixture
`byval-struct-captured-by-escaping-lambda` (not leak-checked for that
reason). A fix moves the struct's fields to the env: the env drop releases
them, as it does an owned `rc` capture.

## Fix directions

- Bind the temporary in a `let` around the call when the slot only reads,
  as `call_release_fresh_rc_args` does for a fresh bare `rc` operand
  (`elab_rc_release_fresh_operand`); the `let`'s field drop then frees it.
- Or give a callee-side drop to a by-value parameter that the callee owns,
  with every caller cloning or refusing a shared view (a global, a `^borrow`,
  a container element) -- a larger change.
