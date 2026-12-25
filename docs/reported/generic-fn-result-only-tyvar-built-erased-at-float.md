# A generic whose type variable is only in its function result is built erased at float

**Severity: medium (silent wrong answer, no diagnostic).** Compiled path and
`tur jit`; `tur --interpret` is right. Found 2026-12-25, the case left by
[float-through-generic-fn-value-reads-wrong-register](../archive/float-through-generic-fn-value-reads-wrong-register.md).
Right at `int` and `cstr`.

## Repro

```turmeric
(defn pick2 [A] [a : int] : (fn [A A] A)
  (fn [x : A y : A] : A y))
(defn gapp-w [A] [f : (fn [int] (fn [A A] A)) v : A w : A] : A
  ((f 1) v w))
(defn gapp-x [A] [g : (fn [A A] A) v : A w : A] : A (g v w))
(defn main [] : int
  (println ((pick2 1) 1.5 2.5))            ; 2.5
  (println (gapp-w pick2 1.5 2.5))         ; prints 1.5, should be 2.5
  (println (gapp-x (pick2 1) 1.5 2.5))     ; prints 1.5, should be 2.5
  0)
```

## Root cause

No ARGUMENT of `pick2` mentions `A`; only the context fixes it. Nothing
then asks for `pick2`'s float clone, so the base runs and its lambda takes
and returns words. `gapp-w`'s and `gapp-x`'s float clones call it with
`double` both ways, so `y` is read from the register `x` was passed in.

- `(gapp-x (pick2 1) ...)`: `emit_abi_register_call`
  (`src/compiler/emit_module.c`) derives a call's bindings from its
  arguments. The call's own type, `(fn [float float] float)`, would bind
  `A`, and the returned-closure clone (`inner_float`) would follow.
- `(gapp-w pick2 ...)`: a generic passed as a VALUE is cloned by
  `emit_abi_scan_one_fn_value` only when its own C signature changes
  (`emit_abi_fn_value_signature`). `pick2`'s does not: it is `int64_t ->
  void *` at every `A`. That path also matches type variables by NAME with
  the consumer's, so it would miss `pick2 [T]`.

The direct call `((pick2 1) 1.5 2.5)` is right because the caller knows the
callee's declared result is still a type variable and passes and reads
words (`float_bits_back`, `src/compiler/emit_expr.c`).

`(gapp-v ident2 4.5)` with `ident2 [A] [a : int] : (fn [A] A)` is the same
defect and prints the right answer: an identity leaves the float register
alone.

## Fix directions

Bind the type variable from the call's or the reference's own type when no
argument does, and clone on a function-typed result that mentions it, as
`emit_inner_closure_needs_float_spec` now does for a returned closure. The
reference path wants its bindings translated to the callee's names first
(`emit_fn_value_translate_bindings` does that for the instance case).
