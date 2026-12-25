# A closure that borrows a linear value can be called after the value is consumed

**Severity:** medium (a use-after-free in a program the linearity check
accepted).

A lambda whose body only borrows a `^linear` value -- passes it to a `^borrow`
parameter -- captures it without consuming it. Nothing then ties the closure
to the value's lifetime: the value can be consumed while the closure is still
callable, and the closure can leave the scope. Found 2026-12-24 resolving
[defer-of-linear-consume-counts-at-registration](../archive/defer-of-linear-consume-counts-at-registration.md);
it does not need a `defer`. Verified on `main` at `2fcae5f2`.

## Repro

```turmeric
(defopaque ^linear H :int)
(defn h-new [n : int] : H
  ```c
  #include <stdlib.h>
  int64_t *p = malloc(sizeof *p); *p = n; return (intptr_t)p;
  ```)
(defn h-free [h : H] : void
  ```c
  #include <stdlib.h>
  free((void *)(intptr_t)h);
  ```)
(defn h-peek [^borrow h : H] : int
  ```c
  return *(int64_t *)(intptr_t)h;
  ```)

(defn mk [h : H] : (fn [] int)
  (let [k (fn [] : int (h-peek h))]
    (h-free h)
    k))                                ; k reads h after the free

(defn main [] : int
  (println ((mk (h-new 3))))
  0)
```

`tur check` is clean. Built with `-fsanitize=address` it is a
`heap-use-after-free` in `h-peek`. The same holds inside one scope
(`(h-free h)` then `(k)`), and for a `defer` of the free with the lambda as
the scope's value.

Without the consume the program is refused, but for the other reason: the
capture does not count as a use, so `h` is TUR-E0100, "dropped without being
consumed".

## Root cause

A variable reference marks a linear binding consumed and a `^borrow` argument
slot hands it back (`src/compiler/elab_call.c`, the `is_linear_consumed =
false` restore). Inside a lambda body that leaves the captured binding
unconsumed, and the closure value carries no record that it borrows `h`. A
partial application through a `^borrow` slot is tracked
(`partial-application-of-borrow-param-consumes-affine-arg`, `elab_let`'s
`pap_recs`: TUR-E0150 when the closure escapes or the argument is consumed
while the closure is in scope); a lambda that borrows the same way is not.

## Fix directions

Give a borrowing lambda the record a borrowing partial application has: the
`let` that binds it refuses (a) the closure used as a value -- returned,
stored, captured -- and (b) a consume of the borrowed binding while the
closure is in scope. `closure_binding_escapes` already answers (a).
