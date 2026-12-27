# A struct of a lambda returned by a call leaks when it is bound in a function that also handles an effect

> **Status:** Open, filed 2026-12-24. Not investigated past the repro.
> **Severity:** low (a leak of the lambda's environment; no memory error,
> no wrong answer). No flag needed.

Found while writing probe `tools/spike/probes/n590.tur` for the
owned-signatures spike. With `--enable=owned-sig` the program below is
leak-free; with no flag it leaks.

## Repro

```turmeric
(defstruct Holder [run : (fn [int] int)  tag : int])
(defeffect Pick [] : bool)
(defn twice [k : int] : Holder
  (let [cap (fn [x : int] : int (+ x k))
        h   (Holder cap 1)]
    (println (cap 1))
    h))
(defn ask [] : int (if (perform (Pick)) 1 2))
(defn main [] : int
  (let [a (twice 3)]
    (println ((.run a) 10)))
  (println (handle (ask) (Pick [] r) (resume r false)))
  0)
```

Built with the fixture leak gate's flags (`-fsanitize=address`, run with
`ASAN_OPTIONS=detect_leaks=1`): 24 bytes leaked in 1 allocation, made in
`twice` (the environment of `cap`). The program prints `4`, `13`, `2`.

Two things are needed. Delete the `handle` line from `main` and nothing
leaks: the same `let` frees `a`'s lambda where its scope ends. Or delete
`(println (cap 1))` from `twice` (the call of the lambda by its own name
after the struct took it) and nothing leaks either.
[closure-stored-beyond-its-let-has-no-owner](closure-stored-beyond-its-let-has-no-owner.md)
lists "a struct in a function that handles its own effect" as freed; this
is that shape with a callee that also calls the lambda by name. The fixture
`tests/fixtures/closure-moved-and-called` holds the shape leak-free in a
`main` with no handler.

## Root cause

Not found. `main` is compiled through the effect backend (`main__cps`)
once it holds a `handle`, and the struct local `a` loses its free there;
the handler and the `let` are separate statements and `a` is not live
across the `handle`.

## Fix directions

Find where a struct local's `drops_fn_fields` mark is dropped for a
function the effect backend compiles when the local's scope ends before
any `perform` or `handle` (`src/compiler/elab_let.c`,
`src/passes/cps_ir.c`). A fixture next to `closure-moved-and-called`
with a `handle` after the `let` would hold it.
