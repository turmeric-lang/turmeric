# An `if` yielding an `Option` inside a CPS function emits an int-to-struct assignment

**Status: RESOLVED 2026-11-29.** An inline join declared at a by-value
aggregate no longer takes the int64 carrier word raw
(`src/compiler/emit_cps_ir.c`). Two halves:

- When the `(none)` arm's binder is filled from the spec's by-value result
  and only delivered to the join, `emit_letraw` hands the join that aggregate
  itself (`letraw_feeds_byval_join`, `byval_sub_name`) -- no reaped box, so a
  loop through the `if` allocates nothing.
- Any other word reaching such a join (the arm's value went through a
  `let`-bound name, a generic `none()` carrier) is read back with the
  carrier->concrete bridge at the delivery (`deliver_word_into_byval_join`),
  which also spells a NULL `None` carrier.

The join record now keeps the param's full `Type` (`ptype`) so the readback
has the concrete type to bridge at. Pinned by
`tests/fixtures/cps-if-yielding-option-into-join` (the report's shape, a
`let`-bound `if`, a nested `if`, the readback path through `let` and `do`,
and a 10000-step loop). Four of its six functions failed to build before.

Writing it turned up
[if-arm-typed-from-unresolved-first-arm](if-arm-typed-from-unresolved-first-arm.md):
`(if c (none) (some i))` -- the `none` arm first -- was a type error before
any CPS lowering (resolved the same day). Kept as filed below.


**Severity:** medium (cc error: the program does not build).

Found 2026-11-28 writing `tests/fixtures/cps-threaded-fn-value-in-if-arm`.
Reproduces on `main` at `d01ed924`, with and without that fix.

```turmeric
(defeffect Ask [] : int)
(defn f [i : int] : int
  (match (if (= (mod i 2) 1) (some i) (none))
    (Some x) (+ x (perform (Ask)))
    (None) 0))
(defn main [] : int
  (println (handle (f 3) (Ask [] k) (resume k 100)))
  0)
```

```
error: incompatible types when assigning to type 'tur_adt_Option__int'
       from type 'int64_t'
```

`f` performs, so it is lowered by the CPS emitter. The `if`'s join parameter
is declared at the `Option`'s by-value aggregate type, and an arm assigns it
the int64 carrier word. Moving the `if` into a helper that does not perform
(`(defn odd-opt [i : int] : (Option int) ...)`, then `(match (odd-opt i) ...)`)
builds and runs.

## Fix directions

- The join param's C type and the arm's delivered value disagree on the
  representation: find where `emit_deliver_ty` (or the inline-join
  assignment in it, `join_param(...) = v`) renders a sum-typed value as its
  carrier, and render it at the aggregate type, or declare the join param as
  the carrier and unbox on read.
- `binder_ctype_full` and the delivered atom's type are the two ends to
  compare.
