# A struct temporary with an owning field, passed by value, leaks the field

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

## Fix directions

- Bind the temporary in a `let` around the call when the slot only reads,
  as `call_release_fresh_rc_args` does for a fresh bare `rc` operand
  (`elab_rc_release_fresh_operand`); the `let`'s field drop then frees it.
- Or give a callee-side drop to a by-value parameter that the callee owns,
  with every caller cloning or refusing a shared view (a global, a `^borrow`,
  a container element) -- a larger change.
