# multishot-resume-into-vec-of-shares-the-vec

Severity: low (wrong answer, `^multishot` only; the interpreter refuses
the shape instead).

## Repro

```turmeric
(defeffect Tick [] : int)
(defn w1 [] : int (vec-len (vec-of 1 2 (perform (Tick)))))
(defn main [] : int
  (println (handle (w1) (Tick [] ^multishot k) (+ (resume k 1) (resume k 2))))
  0)
```

Each resumption should evaluate `(vec-of 1 2 <answer>)` to a new three-element
vector, for `3 + 3 = 6`. Compiled and under `tur jit`, it prints `7`.
`tur --interpret` stops with "this continuation has already been resumed"
(the multi-shot path does not descend the perform in a `vec-of` argument).
The `let`-bound form `(let [v (vec-of 1 2 (perform (Tick)))] (vec-len v))`
gives the same `7`. It is flag-independent.

## Root cause

`vec-of` is emitted as a `vec_new` followed by one push per argument, and the
`vec_new` runs before the arguments are evaluated. The perform in the third
argument therefore captures a continuation that already holds the half-built
Vec, and both resumptions push into that one object (`[1 2 1]`, then
`[1 2 1 2]`). See the `__ps_N = vec_new__spec...()` that precedes the pushes in
`tur emit-c` output.

## Fix directions

1. Evaluate a `vec-of`'s non-trivial arguments into temporaries before the
   `vec_new` (only when an argument may perform, so the common path keeps its
   shape).
2. Have the interpreter's multi-shot path descend `vec-of` arguments, so the
   engines agree on the answer rather than one refusing.

Found probing a captured `^mut (Option (Vec int))` set from a performing
function (aggregate-mut-captured-by-lambda-copied-compiled).
