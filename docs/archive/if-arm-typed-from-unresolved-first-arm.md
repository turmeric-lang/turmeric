# `(if c (none) (some i))` is typed `(Option A)`: the `if` keeps an unresolved first arm's type

**Status: RESOLVED 2026-11-29.** Three changes, because grounding the join
exposed two emitter gaps behind it:

- **The join** (`elab_ground_arm_join`, `src/compiler/elab_structs.c`). Two
  arms over one ADT that are `type_eq` only because a type variable reads as
  a wildcard now join slot by slot, each open variable grounded against its
  peer (`arm_ground_join`, which unlike `arm_arg_join` never takes the
  tolerant `type_eq` shortcut at an application). `(Option A)` + `(Option
  int)` is `(Option int)`; `(Result T cstr)` + `(Result int E)` is `(Result
  int cstr)`. Used by the `if` join (`elab_forms.c`), the constructor-pattern
  `match` join (`match_arm_type_compatible`) and the literal-pattern one. It
  answers only when the result is concrete, so an arm with an open
  constructor slot keeps its carrier rule, and a generic body whose arm names
  the signature's own variable keeps the old type.
- **A carrier arm into a by-value merge temp** (`emit_expr.c`,
  `if_arm_carrier_word_into_byval_temp`). A concrete join declares the merge
  temp by value. An arm that really is the int64 carrier -- a generic call's
  result, `(id-opt (none))` -- was assigned into it raw. That was a cc error
  on `main` already with the arms the other way round (`(if c o (id-opt
  (none)))`); the arm is now read back with the carrier->concrete bridge, in
  `if` arms and in `match` arms (`match_arm_carrier_bridge` now takes the
  match's type).
- **An instance method's carrier return** (`emit_fns.c`, the
  `inst_method_carrier_spill` path). With the join concrete, the ABI scan
  builds each arm's constructor by value, but the arm's own type still read
  as the carrier, so a carrier-returning instance method returned the
  aggregate through a bare `(int64_t)(intptr_t)` cast
  (`generic-wrapper-tail-forwards-return-dispatch`,
  `generic-wrapper-over-return-dispatch-method`). The spill now sizes the box
  from what the hoist temp holds.

`tests/fixtures/byval-result-field-access`'s snapshot moved: its `parse`
(declared the bare `Result`) now builds both arms by value and boxes at the
return, where it called the carrier constructors before; same output.

Pinned by `tests/fixtures/if-arm-grounded-by-later-arm` (leak-checked): none
first, err first, both `match` forms, the carrier arm in both positions and
as a `match` arm, a generic body, and the CPS versions. Kept as filed below.


**Severity:** low-medium (type error on a correct program; reordering the arms
or ascribing the `if` works around it).

Found 2026-11-29 fixing
[cps-if-yielding-option-assigns-carrier-to-aggregate](cps-if-yielding-option-assigns-carrier-to-aggregate.md).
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
