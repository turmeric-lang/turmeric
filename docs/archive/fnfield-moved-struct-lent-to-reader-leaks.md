# A closure-owning struct handed to a function that only reads it leaked its closures

**Severity: medium (a leak of every closure env per call).** Found
2026-12-03 while building owned-containers-plan P5's by-value struct lend.
Independent of `--enable=owned-containers`. **RESOLVED 2026-12-03** (see
Fix, below).

## Repro

```turmeric
(defstruct Only [g : (fn [int] int)])
(defn use1 [o : Only] : int ((. o g) 3))
(defn t [k : int] : int
  (let [o (Only (fn [x : int] : int (+ x k)))]
    (use1 o)))
```

Each `(t k)` leaked the lambda's 24-byte env. `(+ 1 (use1 o))`, and
`r (use1 o)` in the same `let`, leaked the same way. So did a self-recursive
helper the struct was handed to.

## Root cause

A struct with a closure field is move-only, so `(use1 o)` moves `o`. The
`let`'s free of its closures (`Binding.drops_fn_fields`, decided in
elab_forms.c's let) requires the binder not to have been moved. That is the
right rule when the move hands the closures to a new owner, such as a `let`
of `o`, a constructor argument, or a returned value. A function parameter is
not one: a callee frees none of its by-value parameter's closures. So the
closures had no owner at all.

The escape walk already answers whether a callee keeps the struct.
`fnfield_struct_escapes` reads `nonretain_fnfield_param_mask`, which holds
when the callee only reads the parameter. It was written for `^copy`
structs, which a call copies rather than moves, and the move guard stopped
a move-only struct before the walk ever ran.

## Fix

The guard now lets a move through when every by-value use of the binder is
a field read or a whole argument of a statically dispatched call, and that
call's result is a scalar (`fnfield_moves_are_call_args`). The scalar result
matters: `(idd o)` returning its parameter hands the closures to the
result's binder, and freeing them from `o` as well would be a double free.
The escape walk then decides as before. A callee that stores the struct (a
global, a `Vec`) or keeps it in any other way stops the free.

Fixture: `fnfield-struct-lent-by-value-freed` (leak-checked; the same output
on all three engines and flag on). It covers a callee that keeps the struct
or returns it, as well as the freed cases.

## Not covered

These shapes still leak, and leaked the same way before:

- a callee that `perform`s while it holds the struct, `(defn asky [o : Only]
  : int ((. o g) (perform (Ask))))`. Its parameter is not inferred
  non-retaining, because a free inside a captured continuation could run
  once per resume;
- a generic identity, `(idg o)` with `[x : A] : A`, whose result binder is
  not the owner;
- a function returning a closure that captured the struct, `(wrap o)`.
  Freeing the closure does not free the struct's closures.
