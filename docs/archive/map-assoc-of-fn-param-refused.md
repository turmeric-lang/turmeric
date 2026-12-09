# `map-assoc` of a function parameter does not compile

> Resolved 2026-12-02 (owned-containers-plan P7, the Map of closures).

**Severity:** moderate -- a route table filled by a helper that takes the
handler, `(defn route! [k f] (set! routes (map-assoc routes k f)))`, did not
compile, flag on or off.

## Repro

```turmeric
(defn route [m : (Map int (fn [int] int)) k : int f : (fn [int] int)]
  : (Map int (fn [int] int))
  (map-assoc m k f))
```

```
stdlib/map.tur:604:38: error: cannot borrow from ptr<void> outside (unsafe ...)
note: in expansion of macro 'map-assoc'
```

## Cause

`map-assoc` asks two type probes about its value, `(tur-wide-byval? (& v))`
and `(tur-rc-value? (& v))`, through a borrow so a move-typed value stays
usable. A `(fn ...)` parameter rides the `ptr<void>` carrier (its binding is
`is_poly_fn`), and `elab_borrow_immut` (src/compiler/elab_structs.c) refuses
`(& x)` of a `ptr<void>` outside `(unsafe ...)` -- a check meant for raw
pointers, not for a function value.

## Fix

`elab_borrow_immut` lets a borrow of an `is_poly_fn` binding through. Under
`--enable=owned-containers` the `tur-rc-value?` fold also reads the function
type off such a binding, so the closure it stores is counted
(`owned-global-map-closures`).
