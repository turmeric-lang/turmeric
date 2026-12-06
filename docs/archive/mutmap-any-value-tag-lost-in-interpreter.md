# The interpreter loses an `any` value's tag through a MutableMap

> **Fixed 2026-12-06** -- the slot keeps the value's tag. See [Fix](#fix).

**Severity: medium (`tur --interpret` reads a struct value back wrong, and
panics on a sum or an `any` value the compiled path runs).**
Flag-independent, interpreter only. Filed 2026-12-03, executing
owned-containers-plan P7; widened the same day (a struct or a sum value,
not only `any`).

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

It is not only `any`. Any value the interpreter does not hold as an int
word loses itself the same way -- found matching a `(MutableMap int (Option
Pos))` read for owned-containers-plan P7:

```turmeric
(defstruct Pos [x : int y : int])
(defn main [] : int
  (let [m (mutmap-new)]
    (mutmap-set! m (hash 1) 1 (Pos 3 4))
    (println (. (mutmap-get m (hash 1) 1) y)))      ; compiled 4, --interpret 2
  (let [m (mutmap-new)]
    (mutmap-set! m (hash 1) 1 (Some 5))
    (println (match (mutmap-get m (hash 1) 1)       ; compiled 5, --interpret
               (Some p) p (None) -1)))              ; "match: no arm matched"
  0)
```

The struct case is a silent wrong answer. A float value reads back right.

A struct with a closure field crashes: calling the field of a read, `((.
(mutmap-get m (hash 1) 1) f) 1)` over a `(MutableMap int Act)` of `(defstruct
Act [n : int items : (Vec int) f : (fn [int] int)])`, is a SEGV under
`--interpret` (the compiled path prints the answer). Found 2026-12-03, P7's
closure-struct elements; `owned-mutmap-struct-elements` carries
`requires.compiled` for it.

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

## Fix

The second direction, without a side table: the tag rides in the slot.
`TurMmSlot` (`src/turi/interpreter_natives.c`) is `{uint8_t tag; int64_t
hash, key, value}`, so seven bytes of padding follow the occupancy byte, and
a `TuriValue` is its tag plus one 8-byte word. The slot gains `uint8_t vtag`
in that padding -- same size, same offsets -- which `mutmap-set!` fills from
the stored value and `mutmap-get`, `mutmap-slot-value` and
`mutmap-eq-storage?` hand back with the word (`mm_slot_val`). Nothing is
boxed, so there is nothing new to own or free, and a resize copies the tag
with the slot. Only these natives touch the slots under `--interpret`: the
owned `-o` variants are rewritten to them there (`elab_owned.c`).

A typed read still works: a value that comes back already tagged passes
through the ascription or re-tag (`leaf_call_result_retag`) that used to
recover it from the static type.

By the time of the fix, the struct, sum and closure-field shapes already ran
(task `turi-mutmap-struct-value-read-untagged`: a leaf call's result is
re-tagged from its concrete type), so `owned-mutmap-struct-elements` loses
its stale `requires.compiled`. Only `any` was still wrong, since it has no
static type to re-tag from.

Fixtures: `mutmap-any-value-roundtrip` (a typed float and bool map,
`mutmap-eq?` over floats, `any` values of four types across a resize, an
overwrite that changes the type, a delete and a take; both engines), and
`owned-global-any-containers`, whose `MutableMap` now stores a float.
