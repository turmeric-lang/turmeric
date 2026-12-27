# A generic function over `(Vec A)` passed as a function value is never emitted

**Severity:** medium (C compile error, no flags needed). Found 2026-12-18 writing
probes for the owned-sig spike.

## Repro

```turmeric
(defn len-of [A] [v : (Vec A)] : int (vec-len v))
(defn use [f : (fn [(Vec int)] int) a : (Vec int)] : int (f a))
(defn main [] : int
  (println (use len-of (vec-of 7 8)))
  0)
```

`tur build` fails in the C compiler:

```
error: 'len_hyof' undeclared here (not in a function)
TUR_FATBOX_DEF(__tur_fatbox_2, __tur_fatshim1, len_hyof)
```

The emitted C holds no definition of `len_hyof` or of any `len_hyof__spec__*`.
Calling `len-of` directly as well does not help.

A generic whose type variable is the whole parameter type works:
`(defn ident [A] [x : A] : A x)` passed as `(fn [int] int)` builds and prints 7.
So the gap is a type variable *inside* a type application (`(Vec A)`). Used as
a value, the function is not instantiated at the slot's type, and the fat box
names the unspecialised function.

## Fix directions

Where a generic global is used as a value into a slot of a ground function type,
unify its signature with the slot's type, request that specialisation, and name it
in the `TUR_FATBOX_DEF` / `TUR_FATBOX_FILL` pair. That is what happens when the type
variable is the parameter type itself. Look for where the direct-tyvar case finds
its instance, and make it look through `TY_APP` too.
