# A program's own `check` or `or-else` could not be called

**Severity: medium (a defn is accepted and then never callable, no warning).**
The STM forms `check` and `or-else` were dispatched for every call with
their arity, inside an `stm` block or not. A program that defines its own
`check` (a common name for a validator) had every `(check x)` elaborate as the
STM guard. Outside a transaction that is `TUR-E0009: check can only be used
inside an stm block`, which points at the call and never mentions the defn.
Unlike `retry` and `stm`, these two names are not reserved special forms, so
TUR-W0042 did not warn at the definition either.

Found 2026-12-04 while writing realistic programs against
owned-containers-plan.

## Repro

```turmeric
(defn check [x : int] : (Result int cstr)
  (if (< x 0) (Err "negative") (Ok (* x 2))))
(defn main [] : int
  (match (check 4)
    (Ok n) (println n)
    (Err e) (println e))
  0)
```

Before the fix this failed with `check can only be used inside an stm block
(TUR-E0009)`.

## Fix

`elab_call.c`, the STM rows of the special-form table: `check` and `or-else`
are taken as STM forms inside an `stm` block (`elab_in_stm`), or when no
binding of that name is in scope. Outside a transaction, the program's own
function is called. Inside a transaction, `check` is still the STM guard,
which is the only meaning it ever had there.

Fixture: `stm-check-or-else-user-defn` (both names called outside a
transaction, and `or-else`/`check` still the STM forms inside one).
