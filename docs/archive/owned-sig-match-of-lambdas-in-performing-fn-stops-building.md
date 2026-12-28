# owned-sig: a function-valued `match` in a function that performs can stop a program building

> Status: **RESOLVED 2026-12-28** (archived). The repro below builds with
> `--enable=owned-sig`, prints `4` and `42`, and leaks nothing (48 B with
> no flag): probe `tools/spike/probes/n756.tur`. The other shape found
> with it was fixed first: probe `n755`. Both came from the
> owned-sig generator (program 297 of seed 155, program 158 of seed 149);
> seeds 146 to 165 have no build failure on the fixed compiler.

**Severity: low (a program that builds without `--enable=owned-sig`
fails to build with it; nothing wrong is run).** The error is the base
compiler's, not a refusal that names the cause.

## Repro

```turmeric
(defdata Two (T2 (fn [int] int) (fn [int] int)) (T0))
(defeffect Ask [n : int] : int)
(defn adder [k : int] : (fn [int] int) (fn [x : int] : int (+ x k)))
(defn case2 [] : int
  (let [k 3]
    (do (let [f13 : (fn [int] int)
              (match (T0)
                (T2 m14 m15) m14
                (T0) (match (T2 (fn [x : int] : int (+ x k)) (fn [x : int] : int (+ x 2)))
                       (T2 m16 m17) m16
                       (T0) (adder 7)))]
          (println (f13 1)))
        (perform (Ask 4)))))
(defn main [] : int
  (println (handle (case2) (Ask [n] r) (resume r (+ n 38))))
  0)
```

With no flag it prints `4` and `42`. With `--enable=owned-sig`, before the fix:

```
error: this effect operation has no lowering here: the enclosing function
left the CPS backend's supported subset, and the direct emitter cannot
lower `perform`.
```

## What builds with the flag

- the same program with `(perform (Ask 4))` replaced by `4` (prints
  `4 4`);
- the inner `match` alone as the `let`'s value, with no outer `match`;
- the two lambdas written in place replaced by calls,
  `(T2 (adder k) (adder 2))`;
- the inner scrutinee an `Option` a call made, `(somef 2)`.

So it takes all of: a `match` as the arm of a `match`, an inner
scrutinee that is a constructor holding a lambda that captures, written
in place, and a function that performs.

## Cause, as far as it was read

The value of the outer `match` is a pattern variable on one arm and the
inner `match` on the other, and the inner scrutinee has to be freed after
its payload is taken out. The pass carries the value past that free in a
local. The effect backend does not lower a local bound to a function
value that is no closure box (`fn_tail_stuck` in
`src/compiler/elab_ownsig.c` describes the limit), so `case2` leaves that
backend and its `perform` has no lowering. Where a tail is a lambda that
captures, written in place, the pass refuses with a message
(`TUR-E0724`, "a function value is the value of a scope that has
something to free, in a function that performs an effect"); here no tail
is one, so nothing is said.

## The fix

A function-valued local that nothing assigns reads the same after the
frees as before them, so the pass writes `(do <free m15> m14)` in place
of `(let [r m14] (do <free m15> r))`: `fn_var_after_ok` in
`src/compiler/elab_ownsig.c`. `TUR_OSIG_NO_FN_VAR_AFTER=1` puts the
carried local back and shows the build error on `n756`.
`TUR_OSIG_DUMP=case2` prints the function as the pass leaves it.

## The other shape

`(match (somef 5) (Some m6) (match (somef 6) (Some m7) (fn ..) (None)
(fn ..)) (None) (fn ..))`, lambdas that capture nothing, both scrutinees
owned: the frees now go before each lambda (the rule looks through the
`let` that binds the inner scrutinee). `TUR_OSIG_NO_FN_TAILS_THRU_LET=1`
puts the old behaviour back and shows the build error on `n755`.
