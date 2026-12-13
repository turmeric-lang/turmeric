# A generic sum's by-value monomorph boxes a wide struct, and nothing owns the box

**Severity: low-medium (a leak of 16+ bytes per construction).**
Flag-independent, compiled path. Filed 2026-12-03, executing
owned-containers-plan P7 (a global sum that holds a plain struct).

## Repro

```turmeric
(defstruct Pos [x : int y : int])
(defdata Hold [A] (Has Pos A) (Gone))
(defn main [] : int
  (let [h (Has (Pos 3 4) 5)
        k h]
    (println (match k (Has p v) (+ (. p y) v) (Gone) 0)))
  0)
```

Built with `-fsanitize=address`: `16 byte(s) leaked in 1 allocation(s)`,
allocated in `ctor_Hold_Has__int`. The same for a `^mut` global of
`(Hold int)` on every `set!` (with or without `--enable=owned-containers`),
and for a local `(Hold (Vec int))`, which leaks its Vec too (a local sum of
containers is not dropped yet: the generic twin of
[sum-with-container-arm-node-never-freed](sum-with-container-arm-node-never-freed.md)).

## Narrowed 2026-12-13: a local that is only read

A `let` local of a fresh value that nothing copies or keeps frees its box
at scope exit now:

```turmeric
(let [h (Has (Pos k 4) 5)]
  (match h (Has p v) (+ (. p y) v) (Gone) 0))
```

The scope-exit free of a sum's payload box (`let_binding_vsp_box_freeable`,
`src/compiler/emit_expr.c`) and its CPS reap
(`emit_let_binding_vsp_box_reapable`) asked only the stdlib Option/Result
rule (`adt_field_is_ros_pointer_box`). While they ask and emit, the walk
they share (`boxed_struct_payload_walk`) now also counts a field
`adt_field_is_wide_box` boxes in a generic defdata's by-value monomorph,
the rule the typedef and the constructor key on (`g_vsp_wide_box`). The
walk's other clients (the erased carrier cell, the owned-container glue, the
match-temporary free, `rc/of`) keep their own answers. The escape walk is the
one `(Option Pt)` already uses, so a copy, a store, a return or a hand-off to
a keeping callee keeps the box, as before. The same goes for a local a fresh
call returns, a value with two boxes (`(Hold Pos)`), an `(Option Shape)`
over a wide by-value sum, those locals in a performing function, freed by
the entry boundary's reap after every resume, and a local in a self-tail-call
loop, freed before each jump. The loop's arguments are read first, which
matters for a struct wider than 16 bytes, whose binder borrows the box.
Fixture
`generic-sum-wide-struct-box-freed` (leak-checked, both flag arms; 528 B in
33 allocations before, 0 now).

Still leaking: the repro above, where `k` is a copy of `h` and both hold
the box. The escape walk reads the copy as an escape, as it does for
`(Option Pt)`. Also still leaking:

- a local handed to a callee, even one that only reads it,
  `(hold-sum h)` in `generic-sum-wide-struct-field-match`. The callee's
  `nonretain_sum_param_mask` takes only Option/Result and type-variable
  parameters (`src/compiler/elab_fns.c`), and that mask has other consumers
  (the drop-after stamp) to audit before it widens;
- a `match` on a fresh call's value with no `let`. Its free runs at the top
  of the arm, before the body, and a binder of a struct wider than 16 bytes
  is an SR4 borrow of the box, not a copy;
- a `^mut` global's every `set!`, and a `(Hold (Vec int))` local.

## Root cause

SR2 gives a generic defdata a by-value monomorph (`tur_adt_Hold__int`), and
the monomorph stores a field wider than a word -- the concrete `Pos` as much
as a type argument instantiated at one -- as an `int64_t` pointer to a
malloc'd box (`types.c`, the monomorph typedef keys off
`adt_field_is_wide_box`; the constructor mallocs the box). The layout keeps
the monomorph in step with the generic int64 carrier a spec reads.

The sum itself flows by value and is a copy type when it holds no move type
(`(Hold int)`): `k` above is a bitwise copy of `h`, so both hold the same
box. No drop glue frees it, and none safely could without knowing that no
copy is left.

Under `--enable=owned-containers` a global whose constructors hold a
container or a closure beside the struct (`(Hold (Vec int))`) is a sum
place, and its `set!` frees the box (fixture `owned-global-struct-sums`):
such a sum is a move type, so the global holds the only copy. A sum of plain
values and structs alone is not a place, for the reason above.

## Fix directions

1. Store a wide by-value field INLINE in the by-value monomorph (as a
   non-generic by-value defdata does), boxing only where the value crosses
   to the int64 carrier. The box would then exist only at the carrier
   boundary, where its owner is the carrier node.
2. Or give the monomorph clone glue that deep-copies the box on copy (as
   `adt_byval_spine_clonable` does for a by-value recursive sum) and drop
   glue that frees it -- costly for a type users read as plain data.
