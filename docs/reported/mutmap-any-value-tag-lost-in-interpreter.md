# The interpreter loses an `any` value's tag through a MutableMap

**Severity: low (`tur --interpret` panics on a program the compiled path
runs).** Flag-independent, interpreter only. Filed 2026-12-03, executing
owned-containers-plan P7.

## Repro

```turmeric
(defn dyn [x : any] : any x)
(defn main [] : int
  (let [mm (:: (mutmap-new) (MutableMap int any))]
    (mutmap-set! mm (hash 1) 1 (dyn 3.75))
    (println (cast (mutmap-get mm (hash 1) 1) float))
    (mutmap-free mm))
  0)
```

`tur run` prints 3.75. `tur --interpret` panics:

```
panic at mm.tur:5: cast: any holds int, not float
```

A `(MutableMap int float)` reads back 3.75 on both engines; only an `any`
value loses its tag.

## Root cause

`native_mutmap_set` (`src/turi/interpreter_natives.c`) stores the value's
`as_int` word in the slot, and `native_mutmap_get` hands it back as
`turi_int(slot->value)`. An `any` value's tag lives in the `TuriValue`, not
in that word, so a float (or a string) comes back as an int. The persistent
Map had the same defect and was fixed by boxing the value
([map-any-value-roundtrip](../../tests/fixtures/map-any-value-roundtrip/input.tur):
`native_map_get_eq` recovers the tag from a box the HAMT owns).

## Fix directions

1. Box a non-int `TuriValue` at `mutmap-set!` and keep a per-map flag that
   the slots hold boxes, as the Map natives do (bit 1 of the HAMT's
   `owned`), freeing them on delete, overwrite and `mutmap-free`.
2. Or keep a side table of tags keyed by slot, as the interpreter's Vec does
   for element tags -- workable here because a MutableMap's slots, unlike a
   persistent trie's, have stable indices until a resize.

`tests/fixtures/owned-global-any-containers` stores ints in its MutableMap
for this reason.
