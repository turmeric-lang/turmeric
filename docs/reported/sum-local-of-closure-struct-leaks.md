# A sum local whose payload is a struct that owns a closure leaks it

**Severity: low (leak, one 16 B box and the closure per construction).**
Flag-independent, compiled path. Filed 2026-12-03, executing
owned-containers-plan P7.

> **Status 2026-12-05: partly fixed.** A `let`-bound sum local built right
> there -- the repro below, the `(. h n)` read, guards, two matches, a named
> function as the closure, a multi-constructor sum -- now drops at scope exit
> through the boxed struct's drop glue (`sum_bcs_walk` in `emit_expr.c`;
> fixtures `sum-local-of-closure-struct-freed`, and
> `sum-local-of-closure-struct-kept` for the copies that get out). Still
> leaking: a match on a fresh call, `(match (mk 3) (Full h) ((. h f) 5) ..)`
> (40 B); an `(Option Handler)` local (24 B, the closure -- the payload box
> is freed); and the same local in a performing function, where the CPS reap
> (`g_scp_reap_mode`) takes only a sum's direct closure fields.

## Repro

```turmeric
(defstruct Handler [f : (fn [int] int) n : int])
(defdata Slot (Full Handler) (Empty))

(defn main [] : int
  (let [s (Full (Handler (fn [x : int] : int {x + 1}) 2))]
    (println (match s (Full h) ((. h f) 5) (Empty) 0)))
  0)
```

Prints 6, and ASan reports 40 B in 2 allocations: the 16 B box
`tur_region_alloc_or_malloc` makes for the Handler, and the closure's 24 B
fat box. `(match s (Full h) (. h n) (Empty) 0)` leaks the same, and an
`(Option Handler)` local leaks its closure (24 B). The same Handler in a
plain `let` -- `(let [h (Handler (fn ...) 2)] ((. h f) 5))` -- is
leak-free, and a `^mut` global of `Slot` frees both under
`--enable=owned-containers` (`owned-global-closure-struct-sums`).

## Root cause

A struct with a closure field `needs_drop_glue`, so a sum's constructor
field of it is boxed (`ctor_Slot_Full((int64_t)(intptr_t)__t208)`, the
CtorField's `drop_inner_def`). Nothing drops a sum local at scope exit: the
`let` emits no glue for `s`, so neither the box nor the struct's closure is
released. A plain struct local gets the owner glue (`closure-moved-into-struct`
and its relatives); the sum around it does not.

## Fix directions

1. Give a by-value sum local whose constructors carry a `drop_inner_def`
   field the drop a plain owner struct gets: at scope exit, switch on its
   tag, run the inner struct's glue on the box's contents and free the box --
   the shape `ov_csum_free_named` (`elab_owned.c`) already builds for a
   global's `set!`, with the same rule that a `match` binder of it is an
   alias, not a second owner.
2. The escape side is the struct owner's: a local that leaves its `let`
   (returned, stored, passed to a keeper) is not dropped there.

Kin: [sum-closure-payload-never-dropped](sum-closure-payload-never-dropped.md)
drops a closure that is itself a by-value sum local's payload; this is the
struct one level further in.
