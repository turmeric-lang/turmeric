# `(if c (none) (some i))` is typed `(Option A)`: the `if` keeps an unresolved first arm's type

**Severity:** low-medium (type error on a correct program; reordering the arms
or ascribing the `if` works around it).

Found 2026-11-29 fixing
[cps-if-yielding-option-assigns-carrier-to-aggregate](../archive/cps-if-yielding-option-assigns-carrier-to-aggregate.md).
Not CPS-specific: it reproduces in a function that performs nothing.

```turmeric
(defn g [i : int] : int
  (match (if (= (mod i 2) 1) (none) (some i))
    (Some x) (+ x 100)
    (None) 0))
(defn main [] : int
  (println (g 4))
  0)
```

```
error [TUR-E0006]: operator lookup failed for '+': got 2 arg(s), first arg type tyvar
```

With the arms the other way round, `(if c (some i) (none))`, it builds and
prints 104. The same holds for `Result`: `(if c (ok i) (err "even"))` leaves
`E` open, so an `(Err e)` arm's `(println e)` fails with "first arg type
tyvar". `(:: (if ...) (Result int cstr))` works.

## Root cause

`elab_forms.c`, the `if` join (around the "if branches have mismatched types"
diagnostic, ~line 6107): `(Option A)` and `(Option int)` are `type_eq` --
the tyvar reads as a wildcard -- so the join falls to its final `else`,
`result_t = then_->type`, and the then arm's `(Option A)` wins.
`if_branches_unify_via_tyvar` already prefers the concrete side, but only for
a bare outermost tyvar, and only when `type_eq` failed first. Nothing grounds
`(none)`'s fresh `A` against the peer, so the `match` binds `x : A`.

`match` has the rule `if` lacks: `match_arm_type_compatible`
(`elab_structs.c`) lets a concrete peer win over an arm with an open slot.

`match` does no better on the two-sided case: `(match b true (err "odd")
false (ok i))` leaves both `T` and `E` open on one arm each, and
`match_arm_type_compatible` has no slot-by-slot grounding for two
non-concrete applications either.

## Fix directions

Tried 2026-11-29 and reverted, so the next attempt starts further on: in the
final `else` of the `if` join, take `else_->type` when it is a concrete
application (`type_app_is_concrete_adt`) of the same ADT and the then arm's
is not. That fixes the report's repro -- the `(none)` arm resolves to
`none__spec__tur_adt_Option__int` and prints 104 -- but:

- A then arm that really is the int64 carrier then lands in a by-value merge
  temp the direct emitter does not bridge:

  ```turmeric
  (defn id-opt [A] [o : (Option A)] : (Option A) o)
  (defn h [i : int o : (Option int)] : int
    (match (if (= (mod i 2) 1) (id-opt (none)) o)
      (Some x) (+ x 100)
      (None) -1))
  ```

  goes from this type error to `incompatible types when assigning to type
  'tur_adt_Option__int' from type 'int64_t'`. The `if` arm needs the
  carrier->concrete readback `match` arms get (`match_arm_carrier_bridge`,
  `emit_expr.c`), or the join must keep the carrier when an arm is one.
- It does nothing for the two-sided `Result` case, which needs each open
  slot grounded against the peer's (`(Result T cstr)` with `(Result int E)`
  is `(Result int cstr)`) -- for `match` too.
