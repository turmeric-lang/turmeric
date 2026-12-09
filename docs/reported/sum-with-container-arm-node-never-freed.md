# A sum with a container in an arm leaks every let-bound node

**Severity: medium (a leak that grows with a running program).**
Flag-independent, the compiled path. Found 2026-12-03 while scoping
owned-containers-plan P7 (a global that is a sum carrying a container).

A `defdata` whose constructors are all scalars is a by-value struct, and a
let-bound value of it costs nothing. Give one constructor a container field
-- `(Drag (Vec int) int)` -- and the whole type moves to the malloc'd
carrier: every constructor call, `(Pick n)` included, `malloc`s a node
(`ctor_Mode_Pick`), and a node bound by `let` is never freed. A function
that builds one per call leaks 24 B per call.

## Repro

```turmeric
(defdata Mode (Idle) (Drag (Vec int) int) (Pick int))
(defn mk [n : int] : int
  (let [p (Pick n)]
    (match p (Pick k) k (Idle) 0 (Drag v k) 0)))
(defn main [] : int
  (println (mk 3))
  0)
```

ASan (`detect_leaks=1`): 24 bytes in 1 allocation, from `ctor_Mode_Pick`.
Drop the `Drag` constructor and the same program allocates nothing: `Mode`
is the by-value `tur_adt_Mode` and `(Pick n)` a stack value.

## Root cause

`adt_sr1_sum_candidate` (`src/compiler/types.c`) admits a sum to the
by-value representation only when every constructor field is a scalar, a
cstr or a closed ADT/struct -- never an application such as `(Vec int)`. A
sum it refuses rides the int64 carrier as a heap node, and nothing owns a
let-bound node: the scope-exit drops cover by-value structs and the
containers the owned-containers flag tracks, not a carrier sum's box. The
same family as
[carrier-sum-option-boxes-have-no-owner](carrier-sum-option-boxes-have-no-owner.md),
which covers the Option/Result builders' cells, not a user `defdata`'s
nodes.

## Fix directions

- Admit a container field to the by-value representation: a `Vec`,
  `MutableMap`, `Map` or `Set` is a pointer word, so `(Drag (Vec int) int)`
  fits the union as well as `(Pick int)` does. Whoever owns the container is
  a separate question (the owned-containers plan's), not the node's.
- Or free a let-bound carrier node at scope exit when the walk that proves a
  container local stays in its `let` (owned-containers P1) proves the node
  does too -- a shallow free: the container in it is not the node's.

## Status (2026-12-04)

Under `--enable=owned-containers` the repro no longer leaks: a let-bound
local of a carrier sum whose fields are plain values and containers is
dropped at scope exit, node and containers together, when its value is
fresh and the walk keeps it in the `let` (owned-containers-plan, "An
optional container or a sum of containers, local or matched"). Flag off, it
leaks as described; a node handed to a function that keeps it, or matched
under a self-recursive tail call, still leaks with the flag on.

## Status (2026-12-05)

A recursive sum of this family met a use-after-free with the flag off: on
an arm that moves the tail out, `(match l (Cons v r) r (Nil) (Nil))` over
`(defdata L (Nil) (Cons (Vec int) L))`, the own pass's shallow discharge
(`emit_own_arm_field_discharge`, `src/compiler/emit_core.c`) freed the
"box" of the by-value field it handed on -- which, on the carrier, is the
tail node itself. The discharge is now limited to by-value products, so the
tail survives; the node and the head container still leak flag-off, as
above. Fixture `carrier-sum-tail-moved-out` (leak-checked, with
`known-leak` naming this report). Under `--enable=owned-containers` the
same arm frees the rest of the node and hands the tail out
(owned-containers-plan, "A deep sum's arm hands out a sub-node").

## Status (2026-12-09)

Narrowed: **the non-recursive repro is fixed with the flag off.** A
non-recursive sum whose `TY_APP` fields are all stdlib containers is now
admitted to the by-value representation (`adt_sr1_sum_candidate`,
`src/compiler/types.c`): a container is one pointer word, so `Mode` is the
by-value `tur_adt_Mode` and `(Pick n)` a stack value, exactly like the
all-scalar twin. The repro allocates nothing; fixture
`sum-with-container-arm-byvalue` (leak-checked) leaked 48,024 B in 2,001
allocations before and is clean now.

Two cases keep the carrier, on purpose:

- **Under `--enable=owned-containers`.** The analysis models a sum carrying
  a container as a node it owns (scope-exit drops, a place's free, sub-node
  moves, R1/R2 over node reads), and admitting it by value broke 13
  `errors/owned-*` refusals and 8 owned fixtures. With the flag on the repro
  already frees its node, so the carrier stays there and graduation (P8)
  inherits it.
- **A recursive sum** (`(defdata L (Cons (Vec int) L) (Nil))`). Still leaks
  every node with the flag off, as above (`carrier-sum-tail-moved-out`).

Still open: the recursive case flag-off, and with the flag on a node handed
to a function that keeps it, or matched under a self-recursive tail call.
