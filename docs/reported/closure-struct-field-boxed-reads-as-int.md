# A struct field whose type is a closure-owning struct is a boxed word that reads back as `int` and is never freed

**Severity: low now (a leak of one box plus its closure per construction;
the typecheck refusal is fixed).** A `defstruct` field whose type is a
by-value struct with drop glue -- one that owns a closure field, such as
`(defstruct ^copy C [run : (fn [int] int) tag : int])` -- is not stored inline.
The owner keeps it as an `int64_t` slot holding a pointer to a heap box of the
inner struct. Two things go wrong:

1. **The field reads back as `int`** -- **fixed 2026-12-02.** `(.a t)` had
   no struct type, so a field read through it -- `(.tag (.a t))`,
   `((.run (.a t)) 10)` -- failed with `error: no typeclass method found
   for 'tag'`. The read is typed as the inner struct now (its def is the
   field's `drop_inner_def`, `elab_typeclasses.c`) and the emitter derefs
   the box (the end of `EX_GET_FIELD` in `emit_expr.c`), the copy a `match`
   binder of the field already took; copies are never dropped, so the
   closure the owner holds is not freed under it. Pinned by
   `tests/fixtures/closure-struct-field-read`.
2. **The box is never freed**, nor the closure the inner struct owns: 16 B
   plus 24 B per construction. **Still open**, and narrower than it looked:
   the owner's drop glue (`drop_glue_tur_adt_Two`) does run the inner glue,
   which drops the closure and frees the box (`tur_region_free`) -- but
   nothing drops the owner local at scope exit, so the glue never runs.

Found 2026-11-29 while writing the fixture for the global-initializer half of
[closure-stored-beyond-its-let-has-no-owner](closure-stored-beyond-its-let-has-no-owner.md).
Before [heap-adt-field-struct-box-never-freed](../archive/heap-adt-field-struct-box-never-freed.md)
the same read-back failure hit a struct field whose struct type held a `^heap`
field (`(.pe o)`: "expected PE, got int"); that one is fixed, because such a
struct is by value and inlined now.

## Repro

```turmeric
(defstruct ^copy C [run : (fn [int] int)  tag : int])
(defstruct Two [a : C  n : int])
(defn dbl [x : int] : int (* x 2))
(defn main [] : int
  (let [t (Two (C dbl 2) 3)]
    (println (.tag (.a t))))   ; error: no typeclass method found for 'tag'
  0)
```

Through a `match` it compiles and prints `2`, and, built as
`tests/run-leak-check.sh` builds:

```
SUMMARY: AddressSanitizer: 40 byte(s) leaked in 2 allocation(s).
```

The emitted owner is `typedef struct tur_adt_Two { int64_t a; int64_t n; }`;
the constructor call boxes the `C` with `tur_region_alloc_or_malloc` and
stores the pointer in `a`.

## Root cause (partial)

`adt_field_is_inline_byval_d` (`src/compiler/types.c`) inlines a nested
by-value struct only when it has no drop glue, to keep the owner trivially
copyable; a struct owning a closure has drop glue, so it is not inlined and
falls to the boxed-word representation. Nothing then (a) gives the field read
the inner struct's type, or (b) frees the box -- the owner's drop glue does not
know the slot is a box. Not traced further.

## Fix directions

1. Inline the field anyway and give the owner drop glue that runs the inner
   struct's glue on the field (the owner stops being trivially copyable; a
   `^copy` owner of a `^copy` inner is still a copy of the closure pointer,
   which is the question every closure-field `^copy` struct already answers).
2. Or keep the box and give it an owner: the outer struct's drop glue frees it
   (after the inner glue), and the field read derefs the box with the inner
   type, as a ros pointer box's binder does.
