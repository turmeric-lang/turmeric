# A fresh `rc` handed to a reader, and a `set!` of an `rc` global, keep a count

**Severity: low (a strong count is never released -- a leak of the block,
never an early free).** Flag-independent, both engines. Found 2026-12-10
probing [rc-field-of-temp-struct-never-released](../archive/rc-field-of-temp-struct-never-released.md),
whose remaining shape is one case of the first half.

**Narrowed 2026-12-10: both halves are fixed for their common shapes.**
A fresh rc -- `(rc/clone r)`, `(rc/of x)`, a call of a Turmeric function
returning one -- handed to `rc/strong-count` or to a parameter the callee
only reads (`rc_read_param_mask`, judged after Pass 2 for a callee defined
later) is bound to a temp and released after the read, when the reader's
result is a plain scalar (`elab_rc_release_fresh_operand`, `elab_call.c`;
fixture `rc-fresh-arg-to-reader-released`). A `set!` of a `^mut` rc
global releases what it overwrites, its shared-view initializer taking a
count of its own (`elab_def`), unless the program `rc/drop`s the global by
hand (`Binding.rc_hand_dropped`); the interpreter's `set!` honours the same
`release_old` (fixture `rc-global-set-releases-replaced`). **Left:** a
reader whose result is not a plain scalar (`(.tag @(rc/clone r))` derefs to
a struct, which could point into the block); a callee the read-only
inference cannot prove, because its own body hands the parameter on to a
function defined after it (`(defn later [x] (fwd x))` with `fwd` below);
and an inline-C reader.

**Narrowed again 2026-12-14.** A fresh rc read through its payload
releases its count after the read: `@(rc/clone o)` of a scalar payload
(`elab_deref`), and a field read whose result is a plain scalar, through
`@` or the auto-deref and down any chain of by-value field reads --
`(.tag @(rc/clone r))`, `(.y (.p @(mk)))`, `(.tag (rc/clone r))`
(`elab_rc_release_fresh_field_read`, `elab_call.c`; fixture
`rc-fresh-deref-read-released`). A function that hands its rc parameter
on to one defined after it is now inferred after that one:
`fwd_gen_order` orders a defn with an `rc<..>` parameter, or a struct one
with an `rc`/`ref` field, like a lossy one (`fgo_ann_is_rc`,
`elab_toplevel.c`), so it and its callers read the callee's final mask.
Two functions that hand the parameter to each other are solved together
once both are in (`elab_rc_read_resolve_forward`, `elab_fns.c`), the rc
twin of `elab_nonretain_resolve_forward`. Fixture
`rc-param-handed-to-later-callee-lent`; the TUR-E0005 that refused
`(+ (later x) (later x))`, `x` read as moved into `later`, was the same
hole. **Left:** a fresh rc derefed into anything but a scalar read --
`(let [b @(rc/clone r)] ..)` and `(match @(rc/clone r) ..)` copy the
struct out, which is safe to release after only when no field of it
points into what the block's release frees -- and an inline-C reader.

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
   [turi-set-does-not-release-replaced-rc](../archive/turi-set-does-not-release-replaced-rc.md).
