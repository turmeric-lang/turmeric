# let-bound-lambda-env-leaks-on-early-return

Severity: low (leak, no diagnostic). A lambda bound by `let` and only called
in its scope has its env freed when the `let` finishes, but not when a
`return` leaves it early -- from the body or from a later binding's init.

## Repro

```turmeric
(defn adder [k : int bad : bool] : int
  (let [f (fn [x : int] : int (+ x k))]
    (when bad (return 0))
    (f 1)))

(defn main [] : int
  (println (adder 7 true))
  (println (adder 7 false))
  0)
```

Compiled with ASan, `(adder 7 true)` leaks the env (24 B); the same holds
for `(let [f (fn ...) h (? (halve n))] ...)` on the `Err` path.

## Root cause

`emit_let_value` (`src/compiler/emit_expr.c`, the "Fat-closure-env scoped
free" block) collects the env frees only when the body holds no `return` or
`throw` (`body_has_return_or_throw`), and emits them after the body. They
are not pushed on the early-exit channel the `any` and spine drops use, so
a `return` -- in the body or in a later binding's init -- skips them. The
comment there records the choice: "an early return would skip the trailing
free, which is a leak, not a UAF."

## Fix directions

Push the env frees on the early-exit channel (as `emit_any_scope_drops`
does) once a `return` that hands the closure out is ruled out --
`let_binding_env_freeable` would have to look at the `return`s too, since
today the gate keeps it from seeing them. Or move the decision into the
elaborator as a scope drop, which the `return` bookkeeping
(`return_.owed_drops`) already covers.

Found 2026-12-04 while fixing
[return-in-let-init-skips-earlier-drops](../archive/return-in-let-init-skips-earlier-drops.md).

## Fix (2026-12-10)

Fix direction 1. `emit_let_value` (`src/compiler/emit_expr.c`) pushes a
freeable lambda's `TUR_CLOSURE_DROP` onto the early-exit channel as soon as
the lambda is bound, whenever the body or a LATER binding's init can
`return`; the channel's mark is now taken before the inits, so a `(? ...)`
in the next binding fires it. A body that returns also collects the trailing
env free for its fall-through path, which it never did. No new gate was
needed: `let_binding_env_freeable`'s escape walk already reads a `return`'s
value, so a lambda the `return` hands out is not freeable, and a freeable
lambda's result cannot point into its env, so the value the `return` hoists
before the channel fires never reaches it.

On the way: `(if c n (return f))` in a binding's init of a fn-valued
function emitted `return f_N;` -- an `int64_t` carrier from a `void *`
function, a `-Wint-conversion` warning and a GCC 14 error. The `return`
arm (`emit_stmt.c`) now casts a fn value through `intptr_t` there too, as
its hoisted path already did.

Fixtures: `let-lambda-env-freed-on-early-return` (leak-checked: body
return, return of a call of the lambda, `?` in a later init, a return
inside a `while`), `let-lambda-returned-early-kept` (the lambda the
`return` hands out stays alive).
