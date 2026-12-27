# An `if` whose one branch is a generic call and whose other is `(Some ...)` yields `None`

**Status: resolved 2026-12-27.** Every row of the table below prints `2`,
and so do the arms the other way round, the `let` and the `set!`. Fixtures
`if-arm-generic-call-niche-option` (the table, and seventeen more arms) and
`if-arm-generic-call-niche-option-inline-c`.

**Severity:** high (a wrong answer with no diagnostic, no flag, five lines).
Base compiler. Found 2026-12-23 by the ownership generator
(`tools/spike/owned-fuzz.py`, seed 15 program 214 of its fifth round; run 60
of [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).
`--enable=owned-sig` prints the same wrong answer.

## Repro

```turmeric
(defn ident [A] [x : A] : A x)
(defn optlen [o : (Option (Vec int))] : int
  (match o (Some v) (vec-len v) (None) -1))
(defn main [] : int
  (println (optlen (if (> 2 2) (ident (Some (vec-of 7))) (Some (vec-of 1 2)))))
  0)
```

Prints `-1`. The condition is false, so the value is `(Some (vec-of 1 2))`
and the answer is `2`.

What changes it, each line a value of the same `if` with the condition
false:

| Then branch | Else branch | Prints | Right |
| --- | --- | --- | --- |
| `(ident (Some (vec-of 7)))` | `(Some (vec-of 1 2))` | `-1` | `2` |
| `(ident (:: (None) (Option (Vec int))))` | `(Some (vec-of 1 2))` | `-1` | `2` |
| `(ident (none-v))`, `none-v` a function returning `None` | `(Some (vec-of 1 2))` | `-1` | `2` |
| `(:: (None) (Option (Vec int)))` | `(Some (vec-of 1 2))` | `2` | `2` |
| `(none-v)` | `(Some (vec-of 1 2))` | `2` | `2` |

The branches the other way round fail too, with the condition true
(`(if (> 4 2) (Some (vec-of 0 8 9 4)) (ident (:: (None) (Option (Vec int)))))`
is `None`; the generator's seed 28 program 96).

So it needs the generic call in one branch. `(optlen (ident (Some (vec-of 1
2 3))))` with no `if` prints `3`. Bound with a `let` and a type annotation,
or stored by `set!` into a global of the type, the `if` gives `None` too.

## Root cause

`emit_if_value` (`src/compiler/emit_expr.c`), not the type checker. The
"one lead" this report first gave was wrong: `ident` is specialized at
`(Option (Vec int))`. Its C name says `tur_adt_Vec__int *` because an
`Option` of a pointer is a niche -- the payload pointer itself, null for
`None` -- so the two types share one C spelling.

When an arm of an `if` is a call that returns its aggregate by value (a
specialized generic call is one), the merge temp is declared at that type
and every arm the emitter does not recognise as already by-value is taken
to be the erased carrier word and read back out of it. The predicates that
recognise an arm all leave a pointer-typed value out, because for a heap
container the readback is a cast and costs nothing either way. For a niche
Option the readback is `tur_opt_value_checked`, which reads a tag: handed a
value that was already the payload, it read the vector's first word as the
tag and returned null.

```c
tur_adt_Vec__int * __ps_217 = (ctor_Option_Some__Vec__int(__t213));
int64_t __t218 = (int64_t)(intptr_t)(__ps_217);
__t206 = (__t218 ? (tur_adt_Vec__int *)(intptr_t)tur_opt_value_checked(__t218)
                 : (tur_adt_Vec__int *)0);
```

So it was wider than the table: any arm that is not a bare local or a
parameter -- a constructor, a call, a field read, a `match`, a `do`, a
`let`, an inner `if` -- and an inner form ending in an inline-C producer
too, whose value the inner merge had already unwrapped once. An
`(Option String)` merge crashed rather than printing `-1`.

## Fix

`emit_niche_merge_value_form`: for a niche merge temp, a value whose emitted
C type is the niche's own pointer type, or a field read, is already in niche
form and is assigned as it is; a value recorded `int64_t` (an inline-C
producer's box) is still read back. The same key the `let` binder's niche
arm already used (`init_niche_from_carrier`). `tests/run.sh`: 5,339 passed,
0 failed, no snapshot moved.
