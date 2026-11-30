# `set!` of a closure field stores a bare C function, and calling it crashes

**Status: RESOLVED 2026-11-30**, found and fixed the same day -- see
[Resolution](#resolution).

**Severity: high (a SEGV on ordinary code).** Found while writing
`mut-cell-shared-by-struct-lambdas-kept` for
[closure-stored-beyond-its-let-has-no-owner](../reported/closure-stored-beyond-its-let-has-no-owner.md).
It reproduced on `main` (`b5e8cc94`).

## Repro

```turmeric
(defstruct Counter [inc : (fn [] int)  get : (fn [] int)])
(defn mk [] : Counter (Counter (fn [] : int 1) (fn [] : int 2)))
(defn main [] : int
  (let [^mut c (mk)]
    (set! (.inc c) (fn [] : int 99))
    (println ((.inc c))))
  0)
```

Segmentation fault. A named defn in place of the lambda crashed the same way.
A capturing lambda, or a `(fn ...)` parameter, ran correctly. But its store
assigned a `void *` to the field's `int64_t` word, which the C compiler warns
about and `tests/run.sh` rejects in a fixture.

## Root cause

A boxed closure field holds a fat handle, a `{ shim, fn }` box or a capturing
env. The constructor call path boxes a bare fn argument into one
(`EX_FN_TO_FAT`, or `EX_POLY_TO_FAT` for a `(fn ...)` parameter's two-word
carrier). The field write, `elab_set_field` (`src/compiler/elab_forms.c`),
only type-checked the value. So `(c).inc = __fn_12;` stored the function's
address, and the field call read the function's code as the box's slot 0 and
jumped through it. The store itself (`emit_set_field_stmt`,
`src/compiler/emit_stmt.c`) never cast a pointer value to the field's word.

## Resolution

- `elab_box_fn_value_for_field` (`src/compiler/elab_call.c`) boxes a value
  stored into a concrete boxed `(fn ...)` field as the constructor path does.
  A thin fn goes through `EX_FN_TO_FAT`, with the field's type as the sink.
  A non-`^fat` `(fn ...)` parameter goes through `EX_POLY_TO_FAT`. A
  capturing lambda, an already boxed fn, and a `^fat` or fat-normalized
  parameter are left alone.
- The field write calls it, and `emit_set_field_stmt` stores a boxed
  closure field's value as `(int64_t)(intptr_t)(...)`.

`tests/fixtures/set-closure-field-stores-bare-fn` covers every kind of value
in by-value and `^heap` structs, and its emitted C has no warning. No other
fixture's emitted C changes, and no turmeric-spices file does.

The first version of the helper kept the field's type as the box's sink
type by pointer. For `set!` that type is a local in `elab_set_field`, so
emission read a dead stack frame: a stack-use-after-return that ASan shows
under `detect_stack_use_after_return=1`. On Linux it happened to read the
right bytes; on the macOS JIT job the two new fixtures printed the wrong
output. The helper keeps an arena copy now.

`set!` of a field still drops nothing: the closure it replaces is not freed.
A struct whose field is replaced is therefore no owner, and its closures
leak. That is one of the shapes `mut-cell-shared-by-struct-lambdas-kept`
records.
