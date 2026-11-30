# A closure read out of a `Vec` and bound by `let` is called as a bare function

**RESOLVED 2026-11-30.** A function type in a type-variable slot is a fat closure
handle, and the type now says so:

- **A type argument that is a function type is a fat handle** (`type_app`,
  `src/compiler/types.c`). `(Vec (fn [int] int))` is `(Vec <fat fn>)` however
  it was spelled, so an element, a field of a generic struct and a pattern
  binding all read it back as one.
- **A generic call whose bare type-variable result resolves to a function
  type yields a fat handle** (`src/compiler/elab_call.c`), wherever the
  binding of that variable came from.
- A C function pointer type (`cfnptr`) is not a closure and is left alone.

Every way into such a slot already made the value fat (a capturing lambda is
its env; a named defn, a captureless lambda and a `(fn ...)` parameter are
boxed there). Only the type an ANNOTATION wrote disagreed, and a `let` trusts
the type. So the repro below, the `vec-pop!` twin, an `if` over a read, and a
field read of a generic struct that a generic function built from an element
(`(.v (box-first v))`, which crashed even as a call head) all work.

`tests/fixtures/vec-fn-element-bound-by-let` pins it on all three engines
(compiled, `tur jit`, `tur --interpret`); it segfaulted before printing
anything on the previous commit.

Checked against the previous commit:
- 13 other fixtures emit different C, all the same respelling: a function
  value in a monomorph's field, parameter or result is declared `void *`
  where it was `int64_t` (one word either way). Their output is unchanged.
- No `expected.c` snapshot changes. `bash tests/run.sh` passes (4467), as
  does `tests/run-turi.sh` (3319 run), and every `requires.leak-check`
  fixture is clean or leaks what its marker records.
- The 14 changed fixtures build with clang 18 with no error or warning, and
  run clean under `-fsanitize=function`.
- No turmeric-spices file changes (`880604a`).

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
