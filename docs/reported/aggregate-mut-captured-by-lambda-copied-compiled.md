# aggregate-mut-captured-by-lambda-copied-compiled

Severity: low-medium (a different answer on the compiled path and the
interpreter, no diagnostic). A lambda that captures a `^mut` local of an
aggregate type -- a container, a struct, a sum -- reads the value the local
had when the lambda was made, compiled and under `tur jit`. Under
`tur --interpret` it reads the local's current value.

## Repro

```turmeric
(defn main [] : int
  (let [^mut v (vec-of 1 2) f (fn [] : int (vec-len v))]
    (set! v (vec-of 1 2 3))
    (println (f)))
  0)
```

`tur run` and `tur jit` print `2`; `tur --interpret` prints `3`. A scalar
`^mut` (`(let [^mut n 2 f (fn [] : int n)] (set! n 3) (f))`) prints `3` on
every engine. Flag-independent; under `--enable=owned-containers` the
compiled answer is the same and the local is not freed (it leaks, as before).

## Root cause

[compiled-closure-copies-a-captured-mut](../archive/compiled-closure-copies-a-captured-mut.md)
moved a captured `^mut` into a shared `TurMutCell` for numbers, bool, cstr,
sym and `any` only, deliberately: "An aggregate, pointer, rc or linear
`^mut` keeps the copying behaviour -- its scope-exit ownership (auto-drop,
drop glue) would have to move into the cell first"
(`elab_let_mut_to_cell`, `src/compiler/elab_forms.c`). The interpreter
shares every captured binding, so the two engines answer differently for
the types left out.

## Fix directions

1. Cell-promote an aggregate `^mut` too, and move its scope-exit drop (and
   under `--enable=owned-containers`, the `set!` patches that free what a
   `set!` replaces) onto the cell's field, so the cell owns the value.
2. Until then, refuse (or warn on) a lambda capturing an aggregate `^mut`
   that a later `set!` reassigns, so the program cannot silently depend on
   which engine runs it.

Found writing `owned-deep-sum-mut-local-viewed` (owned-containers-plan P5),
whose lambda case was left out of the fixture for this reason.
