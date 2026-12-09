# An `rc` field read through a reference took no count where it became an owner

**Severity: high (heap-use-after-free in the default build).** Filed and
**RESOLVED 2026-12-02**, found executing owned-containers-plan P7 (an `rc`
field in a struct global, rebuilt from `(& g)`). The twin of
[rc-global-read-moves-out-of-the-global](rc-global-read-moves-out-of-the-global.md),
for a read through `@`.

## Repro (before)

```turmeric
(defstruct ^move Blob [tag : int])
(defstruct Hold [count : rc<Blob> n : int])

(defn getc [w : &Hold] : rc<Blob> (. @w count))
(defn use-c [w : &Hold] : int (let [x (getc w)] (rc/strong-count x)))

(defn main [] : int
  (let [h (Hold (rc/of (make-struct Blob 7)) 0)]
    (println (use-c (& h)))
    (println (use-c (& h))))   ; ASan: heap-use-after-free in rc_strong_count
  0)
```

A constructor storing `(. @w count)` into a struct a `let` drops, and a
rebuild `(S (. @w items) (. @w count))` stored into a global, were the same.

## Root cause

A shared view -- something read out of a value the reader does not own --
takes a count of its own where it becomes an owner (a let-init, a function's
result, a `return`, a constructor's `rc` field: `elab_clone_shared_rc`,
`elab_clone_shared_rc_product`). `elab_expr_is_shared_view` knew a global, a
`^borrow`, a binder of one, a container element read and a field of any of
those, but not a deref: `(. @w count)` walked down to `EX_DEREF` and answered
"owned", so the handle was handed on with no count, and its new owner's
release took the struct's.

## Fix

`elab_expr_is_shared_view` (elab_forms.c): what a deref reads -- through a
`&T` parameter, a `ref`, a `ptr`, an rc's payload -- is owned by what it
points into, never by the reader, so `EX_DEREF` is a shared view. A field of
it is too, and `@w` handed back whole clones each of its `rc` handles
(`elab_clone_rc_fields`); the owned-containers rebuild inference (`ov_rb_tail`)
looks through that wrapper.

Pinned by `tests/fixtures/rc-field-read-through-ref-cloned` (leak-checked:
no use-after-free; each count is the struct's one plus the owner's), and,
under `--enable=owned-containers`, by `owned-global-struct-rc`.
