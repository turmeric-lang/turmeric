# owned-sig: a function-valued `match` in a function that performs can stop a program building

> Status: open, one shape known (below). A second shape found the same
> day is fixed (probe `tools/spike/probes/n755.tur`, clean). Both were
> found 2026-12-27 by the owned-sig generator on fresh seeds (program 297
> of seed 155, program 158 of seed 149) and both fail the same way on the
> compiler of commit `ac2a6548`, which is older than that day's change, so
> neither came from it.

**Severity: low (a program that builds without `--enable=owned-sig`
fails to build with it; nothing wrong is run).** The error is the base
compiler's, not a refusal that names the cause.

## Repro (open)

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

With no flag it prints `4` and `42`. With `--enable=owned-sig`:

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

## Fix directions

- Refuse it with the same message: extend that test from "a tail is a
  capturing lambda" to "the value is carried in a local and the function
  performs".
- Or keep the value out of a local: free the scrutinee's other payload
  in the arm, before the arm's value, as is done for tails that capture
  nothing (`fn_tails_place`).

## The shape that is fixed

`(match (somef 5) (Some m6) (match (somef 6) (Some m7) (fn ..) (None)
(fn ..)) (None) (fn ..))`, lambdas that capture nothing, both scrutinees
owned: the frees now go before each lambda (the rule looks through the
`let` that binds the inner scrutinee). `TUR_OSIG_NO_FN_TAILS_THRU_LET=1`
puts the old behaviour back and shows the build error on `n755`.
