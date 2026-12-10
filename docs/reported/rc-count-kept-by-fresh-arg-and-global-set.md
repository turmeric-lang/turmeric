# A fresh `rc` handed to a reader, and a `set!` of an `rc` global, keep a count

**Severity: low (a strong count is never released -- a leak of the block,
never an early free).** Flag-independent, both engines. Found 2026-12-10
probing [rc-field-of-temp-struct-never-released](rc-field-of-temp-struct-never-released.md),
whose remaining shape is one case of the first half.

## Repro

```turmeric
(defstruct ^move Blob [tag : int])
(def ^mut r : rc<Blob> (rc/of (make-struct Blob 7)))
(defn cnt [x : rc<Blob>] : int (rc/strong-count x))
(defn main [] : int
  (println (rc/strong-count (rc/clone r)))   ; 2
  (println (rc/strong-count r))              ; 2, wants 1
  (println (cnt (rc/clone r)))               ; 3
  (println (rc/strong-count r))              ; 3, wants 1
  (println (.tag @(rc/clone r)))             ; 7
  (println (rc/strong-count r))              ; 4, wants 1
  (let [t (rc/clone r)] (println (rc/strong-count t)))
  (println (rc/strong-count r))              ; 4 -- the let released its own
  0)
```

```turmeric
(def o : rc<int> (rc/of 1))
(def ^mut g : rc<int> (rc/clone o))
(defn main [] : int
  (println (rc/strong-count o))   ; 2
  (set! g (rc/of 2))
  (println (rc/strong-count o))   ; 2, wants 1
  0)
```

## Root cause

1. **A fresh rc as an argument.** A value that carries its own count -- an
   `(rc/clone ..)`, `(rc/of ..)`, a call returning a fresh rc -- handed to a
   reader that only borrows it (`rc/strong-count`, `@`, a user function
   whose parameter `rc_read_param_mask` lends) has no owner: the reader does
   not release it and nothing named it. A `let` of the same value releases
   it at scope exit (the auto-drop `elab_forms.c` injects).
2. **A `set!` of an rc global.** `elab_set_rc_release` (`elab_core.c`) marks
   a `set!` `release_old` only for a `let`-bound `^mut` rc, the bindings the
   scope-exit auto-drop covers; a global's store never releases what it
   overwrites. It cannot simply be extended: a global's initializer is not
   normalized to a count of its own -- `(def ^mut g : rc<int> o)` over
   another global leaves `o`'s count at 1 -- so releasing on the first
   `set!` would take `o`'s count.

## Fix directions

1. Bind a fresh rc argument of a borrowing reader in a `let`, so the
   auto-drop owns it -- the shape `elab_bind_rc_struct_temp` already uses for
   an rc struct temporary. Only where the parameter is lent; a keeping
   parameter takes the count over.
2. Clone a shared-view initializer of an rc global (`elab_rc_shared_view_var`,
   a field read), as `elab_set_rc_release` normalizes a `set!` value; then
   mark the global's `set!`s `release_old`, with the same normalization of
   their values. The interpreter half is
   [turi-set-does-not-release-replaced-rc](turi-set-does-not-release-replaced-rc.md).
