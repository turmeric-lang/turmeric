# A call's join before a `while` of handles named an undeclared `__kont`

**Severity: medium (build failure, valid program).** Fixed 2026-12-06.
Flag-independent, compiled path. Found while writing the
`cps-recursive-sum-spine-dropped` fixture
([cps-recursive-sum-spine-never-dropped](../reported/cps-recursive-sum-spine-never-dropped.md)).

## Repro

```turmeric
(defeffect Tick [] : int)
(defn tk [] : int (+ 1 (perform (Tick))))
(defn start [] : int
  (handle (tk) (Tick [] k) (resume k 5)))
(defn main [] : int
  (println (start))
  (let [^mut i 0 ^mut acc 0]
    (while (< i 3)
      (set! acc (+ acc (handle (tk) (Tick [] k) (resume k 1))))
      (set! i (+ i 1)))
    (println acc))
  0)
```

The C compiler rejected the output: `'__kont' undeclared`.

## Root cause

`main` calls `start`, a CPS function, in non-tail position, so the rest of
`main` became a heap join. With no captures, no CPS tail call and no
`perform` in it, the join was lifted as a value-only `LH_PERFORM_CONT` frame,
which has no `__kont` parameter. But the rest held a native `while` loop
(CT_LOOP), whose helper is entered with the chain its exit runs: `__kont`, or
an escaping join framed over it when statements follow the loop.
`jbody_has_delim` (`src/compiler/emit_cps_ir.c`) looked for a `handle` or
`reset` but never descended into, or counted, a loop.

## Fix

`jbody_has_delim` answers true for a CT_LOOP, so such a join is lifted as an
`LH_RESUME_CONT` resume frame, which receives its downstream chain as
`__kont`. Fixture: `cps-join-before-native-loop`.
