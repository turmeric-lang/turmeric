# An `if` whose one branch is a generic call and whose other is `(Some ...)` yields `None`

**Status: open.** Not started.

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

Not traced to the line. One lead: the emitted C holds one specialization of
`ident` for this program, and it is at `(Vec int)`, not at `(Option (Vec
int))`:

```c
static tur_adt_Vec__int * ident__spec__tur_adt_Vec__int___tur_adt_Vec__int__(tur_adt_Vec__int * x) {
        return x;
}
```

That reads as the type variable `A` being bound from the other branch's
`(Some (vec-of 1 2))` to the payload type, so the `if` is joined at the
wrong type and the else branch's value is read as something else.

## Fix directions

- Find where the `if`'s two branches are unified when one is a call of a
  function with a type variable result and the other a constructor
  application checked against an expected type; the constructor's payload
  type should not reach `A`.
- A fixture with the table above.
