# A closure read out of a `Vec` and bound by `let` is called as a bare function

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

This is phase P0 of the plan above: its rule for reads is about exactly this
spelling.
