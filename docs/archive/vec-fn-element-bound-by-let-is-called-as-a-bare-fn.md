# A closure read out of a `Vec` and bound by `let` is called as a bare function

**RESOLVED 2026-11-30, narrowed 2026-12-01.** A function value that comes out
of a type-variable slot is a fat closure handle, and the two places that read
one out now say so:

- **A generic call whose bare type-variable result resolves to a function
  type** (`vec-get`, `vec-pop!`, any `[A] ... : A`) is wrapped in an
  ascription to the fat form of that type (`src/compiler/elab_call.c`). A
  `let` bound to it, an `if` arm, an argument and a struct field all see a
  fat handle.
- **A field read of a generic struct whose field is declared as a type
  variable** (`(.v b)` on a `(Bx (fn [int] int))`) is typed fat
  (`src/compiler/elab_typeclasses.c`).
- A C function pointer type (`cfnptr`) is not a closure and is left alone.

Every way into such a slot already made the value fat (a capturing lambda is
its env; a named defn, a captureless lambda and a `(fn ...)` parameter are
boxed there). Only the type an ANNOTATION wrote disagreed, and a `let` trusts
the type. So the repro below, the `vec-pop!` twin, an `if` over a read, and a
field read of a generic struct that a generic function built from an element
(`(.v (box-first v))`, which crashed even as a call head) all work.

**Why the value is marked where it is read, not in the type.** The first
version of this fix (2026-11-30) made the TYPE say it: a function type used
as a type argument was marked fat when the application was built, and the
generic call's own result type was marked too. That changed how a
specialized generic's signature is spelled (`void *` where it was `int64_t`)
without changing what its body resolves the variable to, because type
applications are built in many places and only one was changed. CI's generic
spec matrix caught it under clang: `mx__spec` declared `void *` and returned
its body's `int64_t` (cells `vecget/gen/fn` and `okval/gen/fn`). Wrapping
the call's RESULT leaves the call, its bindings and the callee's signature
exactly as they were, so nothing but the consumer of the value changes.

`tests/fixtures/vec-fn-element-bound-by-let` pins it on all three engines
(compiled, `tur jit`, `tur --interpret`); it segfaulted before printing
anything on the commit before the fix.

Checked against the commit before the fix:
- No other fixture's emitted C changes (the two `r7rs-tail-calls` fixtures
  differ only in `#line` paths), and no `expected.c` snapshot does.
- The generic spec matrix passes under clang, all 4066 cells.
- `bash tests/run.sh` and `tests/run-turi.sh` pass, and every
  `requires.leak-check` fixture is clean or leaks what its marker records.

The original report follows.

**Severity: medium-high (a segfault in a program that compiles with no
diagnostic).** Found 2026-11-30 while measuring for
[owned-containers-plan](../upcoming/owned-containers-plan.md). Not a
regression of that work: no change on its branch touches a vec read.

## Repro

```turmeric
(defn main [] : int
  (let [k                        3
        v : (Vec (fn [int] int)) (vec-new)]
    (vec-push! v (fn [x : int] : int (+ x k)))
    (let [g (vec-get v 0)]
      (println (g 1)))      ; segfault
    0))
```

The call-head spelling works and prints 4:

```turmeric
(println ((vec-get v 0) 1))
```

Annotating the binding (`g : (fn [int] int)`) or ascribing the read
(`(:: (vec-get v 0) (fn [int] int))`) does not help: both crash the same way.

## Root cause

The element is a fat closure handle (the env pointer). The `let` binds it as a
thin function pointer and calls it as one:

```c
int64_t (*g)(int64_t) = (int64_t (*)(int64_t))(intptr_t)(__ps_208);
int64_t __ps_209 = (((int64_t (*)(int64_t))(intptr_t)g)(INT64_C(1)));
```

That jumps into the env box. The call-head path uses the fat protocol instead:
it reads the thunk from slot 0 and passes the handle as the env.

So an fn value that arrives through a type-variable result (`vec-get`'s `A`)
and is then bound by a `let` loses its representation. The same family as
[fn-value-through-if-or-match-loses-its-representation](../archive/fn-value-through-if-or-match-loses-its-representation.md)
and
[fn-param-at-type-variable-slot-boxed-per-call](../archive/fn-param-at-type-variable-slot-boxed-per-call.md).

## Fix directions

- Bind a `let` whose init is an fn value read from a type-variable result as
  the fat handle it is, and call it by the fat protocol, as the call head
  does.
- Or refuse the binding with a diagnostic until that is done. A segfault with
  no message is the part that should not stand.

This was phase P0 of the plan above: its rule for reads is about exactly this
spelling.
