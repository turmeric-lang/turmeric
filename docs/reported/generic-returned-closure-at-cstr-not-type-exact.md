# A closure a generic returns at `cstr` is called through the wrong function type

**Severity: low on native targets (the answer is right), a trap where
indirect calls are checked** -- clang's `-fsanitize=function`, and
`call_indirect` on WebAssembly. Found 2026-12-25 while fixing
[float-through-generic-fn-value-reads-wrong-register](../archive/float-through-generic-fn-value-reads-wrong-register.md);
present on `main` before it. Not in the fixture corpus until now, which is
why the `fnsan` gate never saw it.

## Repro

```turmeric
(defn konst1 [A] [x : A] : (fn [int] A)
  (fn [a : int] : A x))
(defn gapp1 [A] [f : (fn [int] A)] : A (f 1))
(defn main [] : int
  (println ((konst1 "s") 1))        ; fine
  (println (gapp1 (konst1 "s")))    ; prints s; traps under fnsan
  0)
```

`tests/fixtures/generic-closure-at-cstr-through-generic-consumer/` holds
this and five more shapes (a parameter at `A`, two levels deep, bound by a
`let`), and carries `known.fnsan`, so `tests/run-fnsan.sh` leaves it out of
the gate and fails when it stops trapping.

## Root cause

A returned closure is cloned per instantiation only when the type variable
binds a float or a by-value aggregate
(`emit_inner_closure_needs_float_spec`, `src/compiler/emit_module.c`): "every
int64-register kind round-trips through the carrier". It does, as a value.
But `konst1`'s lambda at `A := cstr` is then the base one, returning
`int64_t`, while `gapp1`'s cstr clone calls its parameter at the resolved
type, `const char *(*)(void *, int64_t)`.

The direct call `((konst1 "s") 1)` is exact because the caller reads the
lambda's recorded signature (the closure-head block in the fat call path,
`src/compiler/emit_expr.c`). A value that has passed through a parameter
has no such record.

## Fix directions

Clone on any binding whose C spelling is not `int64_t`, as is done for a
float -- at every depth, which `emit_abi_link_returned_closure_chain` and
the captureless path in `emit_abi_scan_one_fn_value` already walk. The
closure-head block then has to name the CLONE's recorded signature when
the callee was specialized (it looks the lambda up under the caller's
spec, which a top-level caller does not have), or `((konst1 "s") 1)` would
start calling a `const char *` clone as `int64_t`.
