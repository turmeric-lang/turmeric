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
