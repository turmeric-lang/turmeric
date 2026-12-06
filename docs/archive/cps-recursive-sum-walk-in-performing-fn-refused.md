# A performing function that walks a recursive by-value sum is refused

> **Fixed 2026-12-05.** Both halves. The non-`^copy` signature refusal: the
> CPS backend admitted a by-value aggregate with drop glue only when every
> owning part was a closure (`byval_fnfield_only_product`,
> `src/compiler/emit_cps_ir.c`). A recursive sum's own spine
> (`drop_inner_def == def`, the `St` in `(SCons :int :St)`) is the same kind of
> word -- a pointer to a heap node -- and every parameter, continuation-env copy
> and slot box of it borrows the head, so it is admitted the same way. The
> repro prints 1, and a walk that recurses after the `perform`, a builder that
> performs, a `^multishot` handler over a reading walk and a closure-chain
> `(defdata Ch (Link (fn [int] int) Ch) (End))` all build and match
> `tur --interpret`. Fixture `cps-recursive-sum-walk-in-performing-fn`. A
> nested owning part other than the sum itself (an rc, a container, another
> recursive sum) still keeps the refusal. The CPS path never drops the spine,
> so these leak their nodes:
> [cps-recursive-sum-spine-never-dropped](../reported/cps-recursive-sum-spine-never-dropped.md).

**Severity was: medium (a false refusal: a plain list walk with a `perform` in it
does not compile; `tur --interpret` runs it).** Flag-independent, compiled
path, CPS backend. Filed 2026-12-05 as fix direction 2 of
[cps-match-boxed-recursive-field-cast-to-struct](../archive/cps-match-boxed-recursive-field-cast-to-struct.md),
which fixed the `^copy` match that does not recurse.

## Repro

```turmeric
(defeffect Tick [] : int)
(defdata St (SNil) (SCons :int :St))
(defn len [xs : St] : int
  (let [_t (perform (Tick))] (match xs (SCons v rest) v _ 0)))
(defn main [] : int
  (println (handle (len (SCons 1 (SCons 2 (SNil)))) (Tick [] k) (resume k 0)))
  0)
```

`tur run` refuses it: "this effect operation has no lowering here: the
enclosing function left the CPS backend's supported subset", on the
`perform`, and the same for the `handle` in `main`. `TUR_TRACE_EVICT=1` shows
`SIG-REJECT eff=1 len` (the `St` parameter) and `SIG-TAINT eff=1 main`.

The `^copy` sum gets past the signature, and the match itself now builds
(fixture `cps-match-copy-sum-recursive-field`). A walk that recurses after the
`perform` is still refused:

```turmeric
(defdata ^copy St (SNil) (SCons :int :St))
(defn len [xs : St] : int
  (let [_t (perform (Tick))] (match xs (SCons v rest) (+ 1 (len rest)) _ 0)))
```

Here the eviction was `BODY-STRUCT-CORE eff=1 len`, and `TUR_TRACE_CORE=1`
printed `[CORE-FAIL] kind=10` (`CT_PERFORM`, `src/passes/cps_ir.h`) twice. Both
print 2 under `tur --interpret`.

> **The `^copy` half is fixed (2026-12-05).** `term_core_ok` runs before the
> function being checked is registered as CPS-reachable, so the arm's call to
> `len` -- the function itself -- read as a call to an uncolored function, and
> a `perform` before an uncolored call is outside the core. The check now
> takes the function under it as reachable (`g_core_self`,
> src/compiler/emit_cps_ir.c), and the walk above prints 2 compiled. Fixture
> `cps-self-call-aggregate-arg-after-perform`. The non-`^copy` repro at the
> top is still refused at the signature (`SIG-REJECT`).

## Root cause (not traced to the line)

- Non-`^copy`: the CPS signature check rejects a recursive by-value sum
  parameter (a move-only value the backend does not thread).
- `^copy` (fixed): the core check did not count the function's own self call
  as CPS-reachable.

## Fix directions

1. Let the signature check thread a recursive by-value sum parameter as the
   `^copy` one is threaded (its self field is a boxed word, so the parameter is
   a by-value struct of words).
2. (Done -- see above.)
