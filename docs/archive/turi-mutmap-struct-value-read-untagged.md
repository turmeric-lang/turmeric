# A MutableMap of structs read back untagged under `--interpret`

**Severity: high (a wrong answer or a crash, with no diagnostic).**
Flag-independent; the tree-walking interpreter only -- the compiled program
was right. Found 2026-12-04 while writing an owned-containers-plan P7 fixture
(`owned-borrow-getter-read`). **RESOLVED 2026-12-04** (see Fix).

```turmeric
(defstruct P [x : int y : int])
(defstruct H [ys : (Vec int) tag : (Vec int)])

(defn main [] : int
  (let [m (mutmap-new)
        n (mutmap-new)
        b (mutmap-new)]
    (mutmap-set! m 1 1 (P 7 9))
    (mutmap-set! n 1 1 (H (vec-of 7) (vec-of 8 8 8 8)))
    (mutmap-set! b 1 1 true)
    (println (.y (mutmap-get m 1 1)))              ; 9 compiled, 2 interpreted
    (println (vec-len (.tag (mutmap-get n 1 1))))  ; 4 compiled, SEGV interpreted
    (println (mutmap-get b 1 1)))                  ; true compiled, 1 interpreted
  0)
```

## Root cause

The interpreter's MutableMap natives (`native_mutmap_set` / `native_mutmap_get`,
`src/turi/interpreter_natives.c`) reimplement the compiled layout, whose slot
holds one `int64_t` value word, so a value's `TuriValue` tag is dropped at the
store and `mutmap-get` hands back `turi_int` of the word. Vec keeps a per-cell
tag beside its buffer (`vec_retag_cell`) and Map boxes the whole `TuriValue`;
MutableMap does neither.

A float or string read survived anyway: `mutmap-get` returns its type variable
`V`, and for those the elaborator wraps the call in the REINTERPRET or
ascription that re-tags the word. A by-value struct gets no wrapper -- the
call's own type is the struct -- so the field read went through
`get_field_extract`'s bare-int path and read the `TuriStruct` header: `.y` is
word 1, the field count. A container field read that way is a small integer,
which `vec-len` dereferenced. A `bool` got its int->bool REINTERPRET, but the
interpreter's REINTERPRET only handled the int->float and int->cstr
directions.

## Fix

- `leaf_call_result_retag` (`src/turi/eval.c`): the driver's leaf-call path
  (DK_CALL_ARG, a native or inline-C callee) re-tags a non-zero `TURI_INT`
  result when the callee declares a bare type-variable result and the call's
  type is a record ADT, through `try_retag_carrier_struct` -- the same guarded
  re-tag `(:: w T)` does (name, field count and constructor must match, and a
  provenance-tracked env only re-tags a word some tag-loss site recorded).
- `EX_REINTERPRET` to `bool` of a `TURI_INT` gives the `TURI_BOOL` the
  compiled program prints.

Fixture `turi-mutmap-struct-and-bool-values` (struct, struct of containers,
float, string and bool values; both engines).
