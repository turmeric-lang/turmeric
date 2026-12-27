# A generic function's `(Vec (fn [] A))` local gets the wrong C type

**Status: open.** Not started.

**Severity:** low (a C compiler warning; the program runs correctly). Any
flags. Found 2026-12-22, when `tools/spike/owned-probes.sh` started checking
for C warnings (probe `n245`).

## Repro

```turmeric
(defn keep-all [A] [x : A] : (Vec (fn [] A))
  (let [v : (Vec (fn [] A)) (vec-new) ^mut y x]
    (vec-push! v (fn [] : A y))
    v))
(defn main [] : int
  (let [v (keep-all 7)]
    (println ((vec-get v 0))))
  0)
```

Prints `7`. The C compiler says, for the `A = int` copy:

```
initialization of 'tur_adt_Vec__int *' from incompatible pointer type
'tur_adt_Vec__fn0__int *' [-Wincompatible-pointer-types]
returning 'tur_adt_Vec__int *' from a function with incompatible return type
'tur_adt_Vec__fn0__int *' [-Wincompatible-pointer-types]
```

`tests/run.sh` fails a fixture on that warning, and newer C compilers make it
an error.

## Root cause

Not traced. The local `v` is declared as a vector of `int`, while its
initializer and the function's result are vectors of functions, so the
annotation `(Vec (fn [] A))` seems to lose its function type when `A` is
replaced.
