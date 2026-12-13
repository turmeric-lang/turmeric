# erased-capture-box-handed-out-by-lambda-result-leaks

Severity: low (a leak of one heap box per call; it was a use-after-free
until 2026-12-13). Inside a generic, a lambda captures a value of a type
variable `A`. A specialization at a by-value struct heap-boxes the struct
into the env's carrier field (`__tur_cbox`). The env's glue frees that box
(`erased-capture-aggregate-box-never-freed`) only when the lambda returns a
scalar. Any other result may hand the box out, as in `(fn [] : (Option A)
(Some x))`, so the box is left to leak there.

## Repro

```turmeric
(defstruct Pt [x : int y : int])
(defn spawn-some [A] [x : A] : int
  (match (await (async (fn [] : (Option A) (Some x))))
    (Some v) 1
    (None) 0))
(defn main [] : int
  (println (spawn-some (Pt 1 2)))
  0)
```

Built with ASan, this leaks the 16-byte `Pt` box. Before the scalar gate,
the spawn's env glue freed it when the fiber finished, and the await then
read the payload out of the freed box. `tur jit` under ASan reported a
heap-use-after-free, and the macOS JIT leg printed a wrong answer for
`generic-spawn-of-tyvar-sum-lambda`.

## Root cause

The lambda is emitted once, against the base layout, where `x` is a carrier
word. `(Some x)` stores that word, which is the box, as the payload. So the
result aliases the env's box, and only the caller's read of the result can
tell when the box is dead. The gate is in the closure fill in
`src/compiler/emit_expr.c` (`cbox_fields`, `res_holds`).

## Fix directions

1. Copy the box when the lambda hands the capture into its result: the
   carrier payload then owns a box of its own, and the env glue keeps
   freeing its box.
2. Or make the result's reader free the box: the await's binder of a
   by-value payload copies the struct out, and could free the payload box
   once it has.
