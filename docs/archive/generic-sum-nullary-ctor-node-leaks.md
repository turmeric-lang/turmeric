# A generic sum's nullary constructor, copied into a by-value monomorph, leaked its node

**RESOLVED 2026-12-03** (found and fixed the same day, executing
owned-containers-plan P7's generic sum places; flag-independent).

**Severity: low (a leak of one node, 16-24 bytes, per evaluation).**

## Repro

```turmeric
(defdata Bag [A] (Full (Vec A) int) (Empty))
(defstruct Holder [b : (Bag int) n : int])
(defn main [] : int
  (let [h (Holder (Empty) 1)]
    (println (. h n)))
  0)
```

Built with `-fsanitize=address`: `24 byte(s) leaked in 1 allocation(s)`,
allocated in `ctor_Bag_Empty`. The same for `(size (Empty))` with a
`(Bag int)` parameter, and for a global's initialiser
`(def holder : Holder (Holder (Empty) 0))`.

## Root cause

A constructor whose arguments do not name the type argument -- the nullary
`(Empty)` -- is typed `(Bag A)` and emitted as the erased constructor,
`ctor_Bag_Empty()`: a malloc'd node on the int64 carrier. Where the value is
wanted as the by-value monomorph SR2 gives a generic sum
(`tur_adt_Bag__int`), the carrier-to-concrete bridge (`emit_core.c`) copies
it out, `(*(tur_adt_Bag__int *)(intptr_t)(node))`, and abandons the node.

The bridge already frees a box it copies out when the box's temp carries
the owned-carrier mark (`emit_owned_carrier_mark`), which the call-result
hoist in `emit_value` (`emit_expr.c`, RM1's fresh-sum-box branch) sets for a
call the freshness analysis says mints its box. That branch marked only an
Option and a Result.

## Fix

The same branch also marks a call that mints a user generic sum (not a
`:heap` one) when it is a constructor, or when its application is a by-value
monomorph (`adt_app_is_byvalue_product`). A constructor is marked whatever
its own type says, since that type may still carry the unsolved variable.
The mark does something only where the bridge copies the node out by value,
and the node is the caller's: a constructor's freshly malloc'd node, which
nothing else holds.

Pinned by `tests/fixtures/generic-sum-nullary-ctor-node-freed` under
`tests/run-leak-check.sh`, and by `owned-global-generic-sums`'
`(Holder (Empty) 0)`.
