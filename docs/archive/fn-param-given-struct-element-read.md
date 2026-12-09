# fn-param-given-struct-element-read

Severity: medium (hard C compile error on the default build, no flag
needed). Found and resolved 2026-12-06.

A by-value struct element read handed straight to a function-typed
parameter did not compile:

```turmeric
(defstruct N2 [q : int r : int])

(defn count-n2 [xs : (Vec N2) p : (fn [N2] bool)] : int
  (let [^mut n 0
        ^mut i 0]
    (while (< i (vec-len xs))
      (when (p (vec-get xs i)) (set! n (+ n 1)))
      (set! i (+ i 1)))
    n))
```

clang: `invalid initializer` (or `passing 'int64_t' to parameter of
incompatible type`). It failed for every width: a one-word struct, a
two-word one, a wider one, and one holding a container. The same call
through a `let`-bound lambda was fixed earlier; the parameter path was not.

## Cause

`(vec-get xs i)` of a by-value struct element yields the carrier word (the
element's box pointer). The typed-thunk dispatch through `p`
(`src/compiler/emit_expr.c`) handed the argument on as if it were the
struct value:

- A WIDE slot (> 8 bytes) is an `int64_t` box pointer (the b4box convention,
  [fat-dispatch-wide-byvalue-aggregate-argument](fat-dispatch-wide-byvalue-aggregate-argument.md)).
  `fat_dispatch_box_arg` boxed the argument again, declaring a `tur_adt_N2`
  temporary initialized from the `int64_t` word: the invalid initializer.
- A NARROW slot (one word) is the struct itself, and the word went straight
  in: the incompatible-type error.

## Resolution

- `fat_dispatch_box_arg`: an argument that is already a carrier word (an
  `int64_t` local in the emitted C) is the box pointer the wide slot wants,
  and passes through unchanged.
- `fat_dispatch_narrow_unbox` (new, called at the two typed-thunk argument
  loops): a carrier-word argument for a narrow by-value struct slot is
  bridged to the struct (`emit_carrier_bridge`, carrier to concrete).

Fixture: `fn-param-given-struct-element-read` (one-, two- and three-word
structs and a struct holding a `(Vec int)`, through function parameters;
the float probe starts from 0.125 so a truncation would show).
