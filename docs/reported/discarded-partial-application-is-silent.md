# A call with too few arguments, in statement position, silently does nothing

**Severity:** low (silent no-op; holds what it captured). Flag-independent.

## Repro

```turmeric
(defn add3 [a : int b : int c : int] : int (+ a (+ b c)))
(defn main [] : int
  (add3 1 2)      ; meant as a call; is a closure, built and thrown away
  (println 5)
  0)
```

`tur check` is silent and the program prints `5`. The same shape with a
real side effect is easy to write by mistake: `(mutmap-set! m 1 10)` --
`mutmap-set!` takes `m h key val` -- builds a closure over `m`, `1` and
`10` and never inserts anything. Under `--enable=owned-containers` the
closure's env then holds `m`, so the map local is not dropped either (found
2026-12-04 probing the path move hand-off).

## Root cause

Auto-currying: an under-saturated call to a `defn` is a partial
application (a closure value), and a `do` item's value is discarded
without asking whether it was a function value nobody calls.

## Fix directions

- Warn (a TUR-W) when a `do` item, a `when`/`while` body statement or any
  other discarded position has a function type that came from a partial
  application of a named `defn`: almost never intended.
- Narrower: warn only when the callee's declared return type is `:void` /
  `:unit` (an effectful call whose result nobody wanted anyway).
