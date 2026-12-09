# owned-param-wrapped-in-sum-other-path-leaks

Severity: low (a leak under `--enable=owned-containers`, never an early free).
Found 2026-12-06, beside
[owned-param-wrapped-in-sum-leaks](../archive/owned-param-wrapped-in-sum-leaks.md).
Narrowed 2026-12-09.

A function that wraps its container parameter in its value on one path
(`owned_wrap_param_mask`) frees nothing on the paths that do not wrap it. Since
2026-12-09 a caller that hands it a FRESH container frees the argument after
the call unless the value holds it (`ov_wrap_guard_drop`, fixture
`owned-param-wrapped-in-sum-other-path`). These shapes still leak.

**A local handed in and matched in place.** This leaks with and without the
flag:

```turmeric
(let [v (vec-of 1 2)]
  (println (match (wrap v) (Ok es) (vec-len es) (Err e) -1))
  (println (vec-len v)))
```

The scrutinee is not fresh because `v` is not, so it is not dropped. `v`
reaches the value (`owned_returns_param_may`), so its own drop is not added
either.

**A value that holds the container below its constructor's fields.** In
`(Option Box)` with `(defstruct Box [xs : (Vec int) n : int])`, a guard
compares only the live constructor's fields, so it cannot see a container
nested inside a struct. It frees nothing there. The same goes for a field
of another container type that could hold the argument as an element, and
for an argument whose own elements could hold a container
(`ov_wrap_res_def`).

**A callee whose facts are not final at the call**, such as a mutual-recursion
cycle (`ping`/`pong`) or one defined after its caller. The guard would free
an argument that a later inference finds the callee keeps, so it is not
built.

## Cause

The callee drops a parameter on the paths that do not move it only when the
parameter is consumed (`own_consumed_param`, `ov_move_handoff`): its callers
then owe it an owner, and R1 checks each call. A constructor in the function's
value is not a move into an owner, so the wrapped parameter is not consumed.
The caller-side guard covers the fresh argument; nothing yet covers the rest.

## Fix directions

- For the local handed in: treat a match scrutinee that is a wrap-mask call
  over a local as that local's lend. The local's scope drops it, and the arms
  take nothing out of it.
- For the struct-nested value: compare through the struct's container
  leaves (`ov_struct_leaves`) as the sum-place free reads them.
- For a cycle: build the guard after the cycle's re-inference settles (the
  hoist runs during elaboration, before it).
