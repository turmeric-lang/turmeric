# `^own` in a function type or on a lambda's parameter is read as one more parameter

**Severity:** low-medium (silently wrong type; the error, when there is one,
points somewhere else). No flags needed. Filed 2026-12-18, found
investigating ownership in function types for the owned-sig spike.

## Repro

In a function type:

```turmeric
(defn apply-own [f : (fn [^own (Vec int)] int) v : (Vec int)] : int (f v 3))
(defn main [] : int 0)
```

`tur check` reports `function 'f' arg 2: expected (Vec int), got int`: the
type was read as a function of two parameters. Written with the intended
call, `(f v)`, the file compiles with no diagnostic at all.

On a lambda's parameter:

```turmeric
(defstruct Box [v : (Vec int)])
(defn apply1 [f : (fn [(Vec int)] Box) v : (Vec int)] : Box (f v))
(defn main [] : int
  (let [b (apply1 (fn [^own x : (Vec int)] : Box (Box x)) (vec-of 1 2 3))]
    (println (vec-len (.v b)))
    0))
```

`tur check` reports that the lambda has type `(fn [(Vec int) (Vec int)] :
Box)`: `^own` became a parameter.

`^own` on a `defn` parameter is fine (it sets the binding's
`own_param_mask`), and `^borrow` is accepted in both of the positions above.

## Root cause

The function-type parser accepts `^borrow` only (`src/compiler/elab_types.c`,
around lines 1805-1830 and 1960-1975), and the lambda parameter list does not
treat `^own` as an attribute; in both places the token falls through to the
ordinary "a name" path.

## Fix directions

- Until function types can state ownership, reject `^own` in a function type
  and in a lambda's parameter list with a diagnostic that says so.
- If [owned-sig-function-type-ownership-investigation](../upcoming/owned-sig-function-type-ownership-investigation.md)
  option (a) is taken, this is where the spelling gets its meaning: no file
  in `stdlib/` or `tests/fixtures/` contains `(fn [^own`, so it is free.
