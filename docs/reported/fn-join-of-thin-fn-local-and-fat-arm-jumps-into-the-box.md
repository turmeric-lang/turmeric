# A `match` or `if` that joins a function a pattern bound with a local holding a plain function jumps into the heap

> Status: open, partly fixed 2026-12-26. Found that day by the owned-sig
> generator (`tools/spike/owned-fuzz.py --seed 105`, program 14). It is
> the base compiler: the crash is the same with no flag.
> **Fixed:** the other arm is an immutable local bound to a lambda that
> captures nothing
> (`tests/fixtures/fn-join-thin-lambda-local-beside-fat-arm`).
> **Not fixed:** the other arm is a local bound to an `if` or `match` of
> such lambdas (the generator's own program, and the second repro below).

**Severity: high.** A segmentation fault in compiled code, from a program
with no `unsafe` and no inline C. The interpreter gives the right answer.

## Repro

Fixed (printed nothing and crashed; prints `9` now):

```turmeric
(defn somef [k : int] : (Option (fn [int] int))
  (Some (fn [x : int] : int (+ x k))))
(defn main [] : int
  (let [f6 (fn [x : int] : int (+ x 2))]
    (println ((match (somef 5)
                (Some m) m
                (None)   f6)
              4))
    0))
```

Still crashes (`tur --interpret` prints `9`):

```turmeric
(defn somef [k : int] : (Option (fn [int] int))
  (Some (fn [x : int] : int (+ x k))))
(defn main [] : int
  (let [f6 : (fn [int] int) (if (> 7 0)
                              (fn [x : int] : int (+ x 1))
                              (fn [x : int] : int (+ x 2)))]
    (println ((match (somef 5)
                (Some m) m
                (None)   f6)
              4))
    0))
```

Under AddressSanitizer: `SEGV on unknown address 0x5030...`, "PC is at a
non-executable region. Maybe a wild jump?".

| The arm beside the pattern-bound `m` | Before | Now |
| --- | --- | --- |
| a local bound to a lambda that captures nothing | crash | right |
| a local bound to a `defn` by name, or a second name for one | right | right |
| a local bound to an `if` or `match` of such lambdas | crash | crash |
| a lambda written in the arm | right | right |
| a `defn` named in the arm | right | right |
| a local bound to a call that returns a lambda, `(adder 2)` | right | right |

With `(adder 5)` in place of the pattern-bound `m`, every row is right:
the call's type says its value is a box, and an older rule converts the
other arm by type.

## Root cause

A function value is a bare code pointer or a box, and which one is a fact
about the binding, not the type (`fn_join_leaf_repr`,
`src/compiler/elab_call.c:1291`). A payload a pattern binds is a box and
its binding says so (`is_fat`), while its type reads as a plain function.
A local bound to a lambda that captures nothing holds the code pointer,
and nothing on its binding said so: the join could not classify it,
left both arms as they were, and typed the result as a plain function.
The caller then called the box's address as code.

A local bound to a `defn` by name was classified already
(`source_binding`); that link is deliberately not made to a lifted
lambda. The fix so far reads `widen_fn_alias`, which a `let` sets on an
immutable local bound to any global function, a lifted lambda included:
such a local is classified as a plain function and converted like one,
with the static box that field already exists for.

## What is left

A local whose initializer is itself a join of plain functions carries no
mark at all. Two directions:

1. Have the `let` record that its initializer's value is a plain
   function wherever it can prove it (an all-plain join returns false
   from `elab_fn_join_to_fat` today and leaves no trace), and classify
   on that.
2. Give a pattern-bound function payload a type that says it is a box,
   so the older by-type rule that already handles `(adder 5)` beside
   such a local handles this too.
