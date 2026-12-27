# byval-struct-container-field-store-int-conversion

> Status: fixed 2026-12-18, in the same change that found it. The field
> store (`emit_set_field_stmt`, `src/compiler/emit_stmt.c`) now writes the
> word, `bag.items = (int64_t)(intptr_t)(v)`, when the receiver is a by-value
> struct, the field's slot is `int64_t`
> (`emit_adt_byval_field_slot_c_type`, `src/compiler/emit_module.c`) and the
> value's C type is a pointer -- what the constructor call already does for
> the same field. Fixture: `tests/fixtures/byval-struct-container-field-store`
> (checked by the suite's emitted-C warning ratchet).

Severity: low to medium. A warning to cc (`-Wint-conversion`), a hard error
under `-Werror` and to gcc 14, which makes it an error by default. No flag
needed. Found while writing probes for the owned-sig spike
(`docs/upcoming/owned-signatures-spike-plan.md`), whose field-store free
rewrites every such store.

## Repro

```turmeric
(defstruct Bag [items : (Vec int) n : int])
(def ^mut bag : Bag (Bag (vec-new) 0))

(defn main [] : int
  (set! (.items bag) (vec-of 4 5))
  (println (vec-len (. bag items)))
  0)
```

`tur build` printed

```
warning: assignment to 'int64_t' {aka 'long int'} from 'tur_adt_Vec__int *'
makes integer from pointer without a cast [-Wint-conversion]
```

for the emitted `(bag_5).items = __t206;`. The same store with the value
bound to a local first, `(let [v (vec-of 1 2 3)] (set! (.items bag) v))`,
warned the same way.

## Root cause

A container field of a by-value struct is declared `int64_t` in the emitted
typedef, and a `(Vec int)` value is a typed pointer, `tur_adt_Vec__int *`.
The constructor call casts each such argument (`ctor_Bag_Bag((int64_t)
(intptr_t)(v), ...)`) and the field read casts back; the field store
assigned the pointer straight into the word. No fixture stored a container
into a by-value struct's field, so the warning ratchet in `tests/run.sh`
never saw it.
