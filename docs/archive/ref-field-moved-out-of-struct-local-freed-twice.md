# A struct's owning `ref` field is freed twice, or after it is used, or never

**RESOLVED 2026-12-11** (filed and fixed the same day, while closing
[cps-struct-with-ref-field-in-performing-fn-refused](cps-struct-with-ref-field-in-performing-fn-refused.md)).

**Severity: high (double free and use-after-free on the default build).**

A by-value struct local with an owning field gets one scope-exit drop per
field (`elab_let`, the byvalue-struct-field-leak injection). Four shapes got
the ownership of that field wrong:

```turmeric
(defstruct Hold [n : int r : ref<int>])

(defn take-out [] : ref<int>          ; use-after-free in the caller:
  (let [h (Hold 1 (ref 100))]         ; the let freed the box it returned
    (.r h)))

(let [h (Hold 1 (ref 150))]           ; double free: `r` and `h` both
  (let [r (.r h)]                     ; freed the box
    (println (deref r))))

(defn mk-reader [] : (fn [] int)      ; use-after-free: the lambda's copy
  (let [h (Hold 1 (ref 200))]         ; read what the let freed (an `rc`
    (fn [] : int (deref (.r h)))))    ; field too)

(defn only-n [h : Hold] : int (+ (.n h) 5))
(let [h (Hold 7 (ref 500))]           ; leak: the call moved `h`, and the
  (println (only-n h)))               ; callee frees no parameter
```

Plus `(let [a (.r h) b (.r h)] ...)`: two owners of one box, accepted.

## Fix

- `is_field_consumed` (`elab_core.c`) counts a read of an owning `ref` field
  anywhere but under a `deref` as taking it out, so the struct's scope exit
  leaves it alone. It also walks `match`, `return` and ascriptions now, and
  its stack grows (it was a fixed 256 entries with no bound check).
- Reading a `ref` field off an owned local moves the local, as reading a
  move-only opaque field does (`elab_affine_field_read_moves`); `deref`
  undoes it (`elab_deref`). A second take is TUR-E0201.
- A struct local captured by a lambda that may outlive the `let` keeps its
  fields (`elab_byval_capture_escapes`, `elab_forms.c`): a leak, never a
  use-after-free. A lambda handed straight to a parameter that only calls
  it (`^borrow`, or the inferred `nonretain_param_mask`), directly or through
  the `let` that hoists it, still lets the struct free them.
- A callee that only reads a struct parameter with a `ref` field is inferred
  so (`rc_read_param_mask`), and the caller lends its local instead of moving
  it, so the caller's scope exit frees the box. The same lend now applies to
  a struct with an `rc` field, which was moved and never released.

Fixtures: `ref-field-of-struct-local-owned-once` (leak-checked),
`byval-struct-captured-by-escaping-lambda` and
`errors/ref-field-taken-out-twice`.

## Left

A struct TEMPORARY passed by value -- `(only-n (Hold 1 (ref 9)))` -- is still
moved into a callee that frees nothing, so its box leaks, and the fields of
a struct an escaping lambda captures are never freed:
[struct-temporary-with-owning-field-passed-by-value-leaks](../reported/struct-temporary-with-owning-field-passed-by-value-leaks.md).
