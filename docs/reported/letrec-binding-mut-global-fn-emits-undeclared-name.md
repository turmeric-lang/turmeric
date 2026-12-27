# `letrec` bound to a `^mut` global of function type emits an undeclared C name

**Severity:** low (C compile error, no flags needed). Filed 2026-12-20.

```turmeric
(def ^mut h : (fn [int] int) (fn [x : int] : int x))
(defn main [] : int
  (letrec [f h]
    (println (f 10)))
  0)
```

The emitted call reads `h`, but the C name of the global is `h_N`:
`error: 'h' undeclared`. This was already the case before the 2026-12-20
alias fix (`elab_letrec` in `src/compiler/elab_forms.c` no longer sets
`source_binding` to a `^mut` global either), so the bad name comes from
somewhere else on the `letrec` path. `let` is right
(`tests/fixtures/let-alias-of-mut-global-fn`).

**Fix directions:** compare the `EX_VAR` that `elab_letrec` builds for the
init of `f` with `elab_let`'s. The global's C name is not resolved.
