# Reading an `rc` global moved out of it, and freed it under the global

**Severity: high (heap-use-after-free in the default build).** Filed and
**RESOLVED 2026-12-02**, found scoping owned-containers-plan P7 (an `rc`
field in a struct global). What is left -- a callee that keeps or hands back
an `rc` parameter it was passed a global for -- is
[rc-param-handed-back-or-kept-from-a-global](../reported/rc-param-handed-back-or-kept-from-a-global.md).

## Repro (before)

```turmeric
(defstruct ^move Blob [tag : int])
(defstruct Hold [count : rc<Blob> n : int])
(def ^mut r : rc<Blob> (rc/of (make-struct Blob 7)))
(def ^mut h : Hold (Hold (rc/of (make-struct Blob 8)) 0))

(defn take-it [] : int (let [x r] (rc/strong-count x)))
(defn get-h [] : rc<Blob> (.count h))
(defn use-h [] : int (let [x (get-h)] (rc/strong-count x)))

(defn main [] : int
  (println (take-it))
  (println (take-it))   ; ASan: heap-use-after-free in rc_strong_count
  (println (use-h))
  (println (use-h))     ; the same
  0)
```

Within one function, `(peek r)` then `(peek r)` was TUR-E0005
(use-after-move): the first use marked the global moved.

## Root cause

An `rc`-typed binding owns one count, released at scope exit. A `let` of a
move-typed variable moves it -- the source's own drop is suppressed -- which
is right for a local and wrong for a global: the global keeps its handle, and
nothing suppresses anything for it, so the new local's release took the
global's own count. A function's result is owned by its caller (whose `let`
releases it), and a function returning `r` or `(.count h)` handed back a word
with no count. A constructor and a `set!` storing `r` were the same.

The struct-sized twin was fixed 2026-09-28
([byvalue-recursive-shared-copies-leak](byvalue-recursive-shared-copies-leak.md)):
a by-value product with `rc` fields copied out of a shared view (a global, a
`^borrow`, a container element, a binder of one) is cloned where it becomes an
owner (`elab_clone_shared_rc_product`). The bare handle was not.

## Fix

- `elab_clone_shared_rc` (elab_forms.c), reached from `elab_own_byval_copy`:
  a shared view of type `rc` -- a global, a `^borrow`, a binder of one, or a
  field of one -- in a value position of a let-init, a function's result or a
  `return` is wrapped in `EX_RC_CLONE`. A let-init that IS a field read is left
  to the rc-field-read-into-var-double-free loop, which keeps its
  explicitly-moved-field exception.
- A constructor's `rc` field argument from a shared view, a `set!` into a
  releasing local (`elab_set_rc_release`) and a `set!` into an `rc` field are
  cloned the same way.
- `elab_rc_shared_view_var`: a use of such a variable is not a move (let-init,
  `return`, `set!` value, a user call's argument).

Pinned by `tests/fixtures/rc-global-read-cloned` (leak-checked: no
use-after-free; the counts it prints are the global's one plus the owner's).
