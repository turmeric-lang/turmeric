# A performing function that walks a recursive by-value sum is refused

**Severity: medium (a false refusal: a plain list walk with a `perform` in it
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

Here the eviction is `BODY-STRUCT-CORE eff=1 len`, and `TUR_TRACE_CORE=1`
prints `[CORE-FAIL] kind=10` (`CT_PERFORM`, `src/passes/cps_ir.h`) twice. Both
print 2 under `tur --interpret`.

## Root cause (not traced to the line)

- Non-`^copy`: the CPS signature check rejects a recursive by-value sum
  parameter (a move-only value the backend does not thread).
- `^copy`: the body-structure core check fails on the `perform` once the arm
  calls `len` on `rest` -- a colored self call over a field of the matched
  sum.

## Fix directions

1. Let the signature check thread a recursive by-value sum parameter as the
   `^copy` one is threaded (its self field is a boxed word, so the parameter is
   a by-value struct of words).
2. Find which CT_PERFORM shape the core check refuses in the recursive walk
   and give it the lowering the non-recursive `^copy` match already gets.
