# A closure that borrows a linear value can be called after the value is consumed

> Status: narrowed 2026-12-25 -- a let-bound borrowing lambda is tied to the
> value it borrows (below). Open: a borrowing lambda that something else
> keeps.

**Severity:** medium (a use-after-free in a program the linearity check
accepted).

A lambda whose body only borrows a `^linear` value -- passes it to a `^borrow`
parameter -- captures it without consuming it. Found 2026-12-24 resolving
[defer-of-linear-consume-counts-at-registration](../archive/defer-of-linear-consume-counts-at-registration.md);
it does not need a `defer`.

## What is checked now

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
    k))                                ; TUR-E0101
```

A lambda records the `^linear` captures its body leaves unconsumed
(`Closure.lin_borrows`, `elab_fn_impl`), and the local a `let` binds it to
carries them (`Binding.lin_borrows`). Every later use of that local -- a call,
or the name as a value -- is refused once one of them is consumed:

```text
error [TUR-E0101]: closure 'k' borrows the linear value 'h', which is
consumed before this use
```

The record follows the closure where the elaborator can see it go:

- another name for the local (`(let [k2 k] ...)`);
- a lambda that captures the local, which lends what it lends;
- an `if`, `match` or `do` whose value is such a lambda.

A lambda that is the value of the scope whose `defer` frees the capture is
`TUR-E0105`: the closure leaves, the value does not.

While the value is live nothing is refused: the closure may be called any
number of times, in a loop, handed to a function, captured, and the value
consumed afterwards. Pinned by `tests/fixtures/linear-borrowing-closure-while-live`
(leak-checked) and five fixtures under `tests/fixtures/errors/linear-borrowing-closure-*`.

An `^affine` capture needs none of this. Capturing it is its one use: the env
owns it from then on, and a later use of the binding is `TUR-E0150`.

## Still open

The record lives on a local. A borrowing lambda that reaches a call some
other way is not followed:

```turmeric
(defstruct Box [run : (fn [] int)])
(let [h (h-new 3)
      b (Box (fn [] : int (h-peek h)))]   ; stored
  (h-free h)
  ((.run b)))                            ; reads h after the free

(defn idf [f : (fn [] int)] : (fn [] int) f)
(let [h (h-new 3)
      k (idf (fn [] : int (h-peek h)))]  ; through a function's result
  (h-free h)
  (k))
```

Both pass `tur check` and are a `heap-use-after-free` under
`-fsanitize=address`. So is a lambda handed to a callee that keeps it (a
server's handler table, a spawned task) and run after the consume.

## Why the rest is not a small step

The first attempt refused a borrowing local used as a value at all --
returned, stored, captured, or passed to a parameter that might keep it
(`closure_binding_escapes`), the rule a borrowing partial application has
([partial-application-of-borrow-param-consumes-affine-arg](../archive/partial-application-of-borrow-param-consumes-affine-arg.md),
TUR-E0150). It
rejected 24 `httpd-*` fixtures: each binds a handler that borrows a linear
channel, hands it to the server, and consumes the channel after the server
has stopped. That order is the program's own knowledge, and nothing in a
function type says whether a callee keeps its function argument past the
call.

## Fix directions

- **A function type that says what it borrows.** A closure value whose type
  carries the lifetime of what it lends (the `'a` lifetimes of the
  [borrow-checking guide](../guides/borrow-checking-and-lifetimes-guide.md)),
  so a struct field, a function
  result or a kept parameter cannot outlive it. This is the general answer.
- **Refuse the stored shapes only.** A borrowing lambda written as a
  constructor argument, or bound from a call's result, with the consume later
  in the same scope. Narrower than the first attempt, and it would still need
  the constructor's value followed the way a local is.
