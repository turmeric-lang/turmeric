# A container field passed as an argument is read after a later argument assigns it

**Status: open.** Not started.

**Severity:** low (a wrong answer, but only when a later argument of the same
call assigns the field an earlier argument reads). Base compiler, no flag.
Found 2026-12-23 while fixing hole 30 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md).

## Repro

```turmeric
(defstruct P [k : int v : (Vec int)])
(defn ln [v : (Vec int) w : int] : int (+ (vec-len v) w))
(defn main [] : int
  (let [^mut p (P 1 (vec-of 1))]
    (println (ln (.v p) (do (set! (.v p) (vec-of 9 9 9)) 5)))
    0))
```

Prints `8`. Arguments run left to right, so `(.v p)` is the one-element
vector and the answer is `6`.

The same call over the `int` field prints the right answer:
`(f (.k p) (do (set! (.k p) 7) 5))` reads `1`. So does a `^mut` local in
place of the field.

A push shows it too, with a global and a named function (found by the
ownership generator, seed 3 program 175 of its fifth round):

```turmeric
(defstruct Box [items : (Vec int) n : int])
(def ^mut gb : Box (Box (:: (vec-new) (Vec int)) 0))
(defn u0 [p : int] : int
  (do (set! (.items gb) (vec-of 1 2 3))
      p))
(defn main [] : int
  (vec-push! (. gb items) (u0 6))
  (println (vec-len (. gb items)))
  0)
```

Prints `4`: the push went into the vector `u0` stored. Read in order, the
target is the old vector and the answer is `3`, which is what the same
program prints with a plain global `(Vec int)` in place of the field.
`--enable=owned-sig` refuses this program ("an operand views a value a later
operand moves, assigns or changes"), except where it keeps the global's old
values (a program that starts threads), and then it prints `4` too.

## Root cause

Not traced. The emitted C computes the later argument into a temporary and
then reads the field in the call itself:

```c
(p_10).v = (int64_t)(intptr_t)(__t211);
int64_t __t215;
__t215 = INT64_C(5);
int64_t __ps_216 = (ln((tur_adt_Vec__int *)(intptr_t)((tur_adt_Vec__int *)(p_10).v), __t215));
```

An `int` field read is copied to a temporary before the later argument
runs; a field of a container type is not.

## Fix direction

Copy a field read used as an argument to a temporary whenever a later
argument is not a plain value, as is done for the `int` field.

`--enable=owned-sig` prints the same `8` (probe
`tools/spike/probes/n529.tur` holds the `^own` form, which also leaks).
