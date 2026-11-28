# A closure a getter hands back to another struct has no owner

**Severity: low (leak, 24 B per closure).** It was a heap-use-after-free on
`main` before the merge that kept this branch's closure-ownership rule (see
[fnfield-struct-binder-frees-borrowed-closure](../archive/fnfield-struct-binder-frees-borrowed-closure.md)):
`main` treated any closure a call returns as the caller's, so the new struct
freed it while the old one still called it. Now nothing frees it.

## Repro

`tests/fixtures/fnfield-getter-closure-not-taken` (leak-checked, `known-leak`):

```turmeric
(defstruct ^copy H [run : (fn [int] int)  tag : int])
(defn get-run [h : H] : (fn [int] int) (.run h))
(defn main [] : int
  (let [k 3
        a (H (fn [x : int] : int (+ x k)) 1)]
    (let [b (H (get-run a) 2)]
      (println ((.run b) 1)))
    (println ((.run a) 10)))
  0)
```

Prints `4` and `13`, then LeakSanitizer reports `a`'s lambda env (24 B).

## Root cause

`a` minted its closure, so it owns it (`Binding.fnfield_owner`), but its
scope-end free needs `fnfield_struct_escapes` (`src/compiler/emit_core.c`) to
find no copy or closure read of `a` that outlives the `let`. `(get-run a)`
hands `a` to a callee that returns one of its closure fields, which the walk
reads as the closure leaving. `b` did not mint the closure
(`fnfield_closure_is_fresh` accepts a call only when it `returns_fresh_closure`),
so it frees nothing either.

## Fix directions

Infer the getter shape per function, as `resalias_fnfield_param_mask` does for
a struct parameter handed back whole: parameter i is a closure-owning struct
the body only reads, except that one closure field of it may be the result.
The escape walk then treats `(get-run a)` as a closure field read of `a`, and
`b` -- built around it -- as a struct alias (`esc_alias_struct_init`), so
`a`'s `let` frees the closure once `b` is dead.
