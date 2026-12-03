# A struct field of a carrier sum read and stored as a plain `int`

**Severity: medium (a refusal of correct code, and an ICE).**
Flag-independent. Found 2026-12-03 while executing owned-containers-plan P7
(a struct global's field of a sum of containers). **RESOLVED 2026-12-03**
(see Fix, below).

A defdata with a container in a constructor rides the int64 carrier (its
value is a pointer to a malloc'd node). A struct field of it is stored
erased, as that word: the field's `full_type` is NULL, its `kind` is
`TY_INT` and `erased_adt` names the sum. Three things followed from reading
only the `kind`:

- `(. h m)` was typed `int`, so it could not be handed to a `Mode`
  parameter or matched without a cast;
- `(set! (.m h) (Drag ...))` was refused: "value type Mode does not match
  field type int";
- once the read was typed as the sum, the call emitter took it for a
  by-value aggregate and spilled it, an internal error: "repr-shadow
  arg-bridge param type=Mode want=concrete got=carrier-i64".

## Repro

```turmeric
(defdata Mode (Idle) (Drag (Vec int) int))
(defstruct H [m : Mode n : int])
(defn size [m : Mode] : int (match m (Drag v k) (vec-len v) (Idle) 0))
(defn main [] : int
  (let [^mut h (H (Drag (vec-of 1 2) 3) 1)]
    (println (size (. h m)))      ; refused: arg is int
    (set! (.m h) (Idle)))         ; refused: Mode vs int
  0)
```

## Fix

- The field read (src/compiler/elab_typeclasses.c, get-field) types an
  erased field of a non-generic sum with more than one constructor as that
  sum.
- The field store (src/compiler/elab_forms.c, `set!` of a field) expects the
  same sum.
- `expr_emits_byvalue_carrier_abi` (src/compiler/emit_expr.c) answers no for
  a field read whose sum's C type is the `int64_t` carrier word.

Fixture `struct-field-carrier-sum-read`.
