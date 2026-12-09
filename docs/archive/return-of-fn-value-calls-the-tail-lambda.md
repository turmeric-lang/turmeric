# return-of-fn-value-calls-the-tail-lambda

**RESOLVED 2026-12-04.** Severity was high: a wrong answer or a SIGSEGV, with
no diagnostic.

A function whose declared result is a function type, with a `(return v)`
before a tail lambda, handed its caller something the caller misread:

```turmeric
(defn times100 [x : int] : int (* x 100))
(def keep : (fn [int] int) (fn [x : int] : int (* x 100)))

(defn pick-named [n : int] : (fn [int] int)
  (do (when (< n 0) (return times100))
      (fn [x : int] : int (+ x n))))

(defn pick-global [n : int] : (fn [int] int)
  (do (when (< n 0) (return keep))
      (fn [x : int] : int (+ x n))))

(defn main [] : int
  (println ((pick-global -1) 3))   ; printed an address, not 300
  (println ((pick-named -1) 2))    ; SIGSEGV, not 200
  0)
```

`tur run` and `tur jit` both; `tur --interpret` was right.

## Root cause

Three things read a function's result from its tail alone, and a `return`
is a result too:

- `returns_closure_fn_binding` (`expr_closure_fn_binding`, elab_core.c) named
  the tail's lambda as THE lambda the function returns, and a caller
  devirtualized `((pick-global -1) 3)` into a direct call of that lambda's
  code on whatever env came back -- `keep`'s, read as the tail lambda's.
- The fn-value tail normalization (`fn_tail_fn_leaf_kinds`,
  `elab_box_thin_fn_tail_leaves`, `elab_normalize_fn_tail_leaves`,
  elab_fns.c) boxes every tail leaf of a fn-valued result into a fat closure,
  and never saw a `return` value: `(return times100)` stayed a bare code
  pointer that the caller dereferenced as a closure box.
- `returns_fresh_closure` peeled `let` bodies down to the lambda without
  looking for a `return` in an init or a statement, so a function that could
  return someone else's closure was taken as returning a fresh env its caller
  frees.

Two `-Wint-conversion` warnings (errors on gcc 14) sat next to it: the
`do`-with-`return` emitter declared its result temp from the `do`'s own type,
which the tail normalization had left thin, and a `return` of a let-bound
closure (the int64 carrier) initialised the `void *` result temp.

## Fix

- `fn_body_closure_fn_binding` (elab_fns.c) keeps the tail's lambda only when
  every `return` outside the lambdas the body writes hands back the same one.
- `fn_ret_leaf_walk` runs the three tail-leaf walks over each `return` value
  too.
- `returns_fresh_closure` is false for a body with a `return` (it may now also
  peel a `do` of statements to its last item -- the statements run before the
  lambda exists).
- emit_expr.c's `do`-with-`return` slot takes the boxed type of its value
  item, and both it and emit_stmt.c's return temp spell a `void *` store
  through `intptr_t`.

Pinned by `tests/fixtures/return-of-fn-value` (named function, closure global,
two named functions, let-bound lambdas, a parameter, a `return` in a `let`
init, a lambda's own `return`). A function with an early `return` is no
longer taken as returning a fresh closure, so its caller keeps the env, as
before for the same shapes without the bug.

Found 2026-12-04 while checking the multi-statement fresh-closure peel for
owned-containers-plan P5.
