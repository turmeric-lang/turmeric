# A struct with a `^heap` ADT field stays on the carrier ABI, and its box is never freed

**Status: RESOLVED 2026-11-29** -- see [Resolution](#resolution).

**Severity: low-medium (leak, one 16-32 B box per construction).** A
`defstruct`, `^copy` or not, with a field whose type is a `^heap` ADT is
built as a heap box behind the `int64_t` carrier (`ctor_<T>_<T>` returns
`int64_t`). Nothing frees that box: not a `let` local of it, not the payload
of a `Result` or `Option` it rides in. The same struct without the `^heap`
field is laid out by value and leaks nothing.

Found 2026-11-28 tracing turmeric-spices' `xml` test leaks under
`TUR_SANITIZE_PROGRAMS=1`. `dom-core`'s
`(defstruct ^copy ParseError [kind : ParseErrorKind msg : String line : int col : int])`
has a `^heap` `ParseErrorKind` field, so every parse error leaks its 32 B
`ParseError` box (`ctor_ParseError_ParseError`, 26 of them across the `xml`
tests). The `String` field is not the cause: opaque fields have been by value
since [opaque-field-struct-box-never-freed](../archive/opaque-field-struct-box-never-freed.md).
Reproduces on `main` at `d00f2f4b`.

## Repro

```turmeric
(defdata ^heap ^copy K (A) (B))
(def a-node : K (A))
(defstruct ^copy PE [kind : K line : int])
(defstruct PM [kind : K line : int])
(defn main [] : int
  (let [p (PE a-node 3)] (println (.line p)))
  (let [q (PM a-node 4)] (println (.line q)))
  0)
```

Built as `tests/run-leak-check.sh` builds:

```
SUMMARY: AddressSanitizer: 32 byte(s) leaked in 2 allocation(s).
```

The emitted constructors are `static int64_t ctor_PE_PE` and `static int64_t
ctor_PM_PM`. Drop the `kind` field, or give it an opaque type instead, and
both become `static tur_adt_PE ctor_PE_PE` (by value) and nothing leaks. The
same holds for the struct as an `(Err ...)` payload matched by a reader.

## Root cause

`adt_is_byvalue_product_d` (`src/compiler/types.c:4199`) admits a field as
by-value when it is an inline by-value aggregate, an `(F Self)` application,
or an opaque. Otherwise it rejects every ADT-typed field
(`fk == TY_ADT ... return false`, `types.c:4238`). A `^heap` ADT is not an
aggregate, though: it is a typed pointer, one word. `adt_field_is_inline_byval_d`
says so ("a :heap ADT is a typed POINTER, not an inline aggregate -- store it
as the pointer carrier"). So the owner could store that word in place, the way
an opaque field is stored; instead the whole struct falls to the carrier ABI,
whose box has no owner.

That is the same mistake opaque-field-struct-box-never-freed fixed for opaque
fields, at `types.c:4234`.

## Fix directions

1. In `adt_is_byvalue_product_d`, admit a `TY_ADT` (or `TY_STRUCT`) field
   whose def `is_heap`, as one word, beside the opaque case. A field read
   then yields the pointer, and the struct copies by value; the `^heap` node
   itself is unchanged (still region-managed, per the memory-usage guide).
2. Watch what moved the last time: the opaque fix changed the inline-C ABI
   of structs passed to C, and `:heap` receivers' field reads. Measure the
   fixture corpus and turmeric-spices (`dom-core`, `xml`, `html`), as
   opaque-field-struct-box-never-freed did, before landing.

## Workaround

Store the `^heap` value behind an opaque handle field, or keep the kind as a
by-value tag (a non-`^heap` `defdata`).

## Resolution

Fix direction 1, in `adt_is_byvalue_product_d` (`src/compiler/types.c`): a
field whose type is a `^heap` ADT (a `defdata ^heap`, or a `^heap` defstruct,
which is one now) is admitted as one word, beside the opaque case. Its slot is
the node's address; the node itself is unchanged. Both repro structs are
by value (`static tur_adt_PE ctor_PE_PE`), with no box to leak, in a `let`, as
an `(Err ...)` payload and nested in another struct.
`tests/fixtures/heap-adt-field-struct-byvalue` pins it (leak-checked).

**A miscompile went with it.** A struct field whose struct type held a
`^heap` field read back as `int`: `(show (.pe o))`, with
`(defstruct Outer [pe : PE extra : int])`, was "function 'show' arg 1:
expected PE, got int" on the previous commit. The fixture covers that too.
The same read-back failure remains for a field whose struct owns a closure:
[closure-struct-field-boxed-reads-as-int](../reported/closure-struct-field-boxed-reads-as-int.md).

Fix direction 2 -- watch what moved -- found three things, all fixed here:

- **The `extern-c` boundary lost a refusal.**
  `errors/extern-c-refuses-region-node` expects a record that holds a `^heap`
  node to be refused as an `extern-c` parameter: foreign code has no emitted
  body, so nothing would note a region node it kept
  ([region-escape-through-unhooked-stores](region-escape-through-unhooked-stores.md)
  item 1). `extern_c_aggregate_ok` refused it only because such a record was
  not a by-value product. It now asks directly
  (`extern_c_record_holds_node`, `src/compiler/elab_fns.c`): a field that is
  a `^heap` ADT, an applied `^heap` type, or a by-value record that holds one
  refuses the record. `call-ptr` already refuses any non-scalar field.
- **A CPS match could not bind a by-value struct out of a carrier sum.**
  turmeric-spices' `xml/tests/transform.tur` and `html/tests/html5lib.tur`
  stopped compiling: dom-core's `TransformError (InputError ParseError)` stays
  a carrier sum (its `ParseError` field, now by value, is not inlined in it),
  so the slot is the pointer to `ParseError`'s box, and the CPS emitter's
  binder (`emit_match`, `src/compiler/emit_cps_ir.c`) cast that word to the
  struct -- "conversion to non-scalar type requested". The direct emitter
  derefs the box (its B3 arm); the CPS binder does too now. This was not new:
  a struct with only an opaque field has been by value since 2026-10-16, and
  the same program built around one fails on the previous commit.
  `tests/fixtures/cps-match-carrier-sum-struct-payload` pins both shapes.
- **A sum over such a struct fell to the carrier ABI.** dom-core's
  `TransformError` was a by-value sum while `ParseError` was a carrier word;
  with `ParseError` by value, the SR1 gate's cycle walk (`adt_graph_reaches`,
  `src/compiler/types.c`) followed `ParseError` into its `String` field, found
  an opaque def with no constructors and answered "reaches", so
  `TransformError` went on the carrier ABI and malloc'd a box per value --
  24 B more leaked in `dom-core/tests/writer.tur`. An opaque is one word (an
  opaque over a struct included), so it breaks an inline cycle as a `^heap`
  pointer does; the walk skips it now. Such a sum is by value with the struct
  inline; the fixture's `TE` pins it. Across the corpus this moved no other
  fixture.

Measured:

- `tests/run.sh`: every fixture passes after the two fixes above, and
  `van-laarhoven-lens-wide-compose`'s snapshot was regenerated.
- Emitted C across the corpus (every fixture's `emit-c`, before and after the
  `types.c` change alone): 7 fixtures differ, all by the ABI move -- a struct
  holding a `^heap` value goes by value, and a few functions return the typed
  pointer instead of the `int64_t` carrier. No fixture changed whether it
  compiles.
- `tests/run-leak-check.sh`: no failures; the new fixture is clean.
- turmeric-spices `3498e64`: the `dom-core`, `xml`, `html` and
  `stats-formula` shards pass (`stats-formula`'s `ParsedFormula`, `PForm` and
  `PExpr` hold `^heap` fields and moved too).
- Their tests under `TUR_SANITIZE_PROGRAMS=1`: no memory-safety error, and
  the same programs report leaks as before. `dom-core` leaks exactly what it
  did. `xml` leaks 136 B less: `ctor_ParseError_ParseError`'s 28 boxes
  (896 B) are gone, and 760 B of that reappear as the payload box of a
  `(Result _ ParseError)` -- one 32-byte copy of the struct -- that some
  consumers do not free (18 of them from `xml/sax`'s `__run`). That box is the
  ordinary by-value-payload ownership question, no longer specific to a
  `^heap` field.
