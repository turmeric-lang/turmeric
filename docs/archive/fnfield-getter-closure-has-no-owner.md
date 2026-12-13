# A closure a getter hands back to another struct has no owner

**RESOLVED 2026-12-13.** The struct escape walk reads a getter call as the
field read it is, so `a`'s `let` frees the closure once `b` is dead. See
"Resolution" at the end.

**Severity: low (leak, 24 B per closure).** It was a heap-use-after-free on
`main` before the merge that kept this branch's closure-ownership rule (see
[fnfield-struct-binder-frees-borrowed-closure](../archive/fnfield-struct-binder-frees-borrowed-closure.md)):
`main` treated any closure a call returns as the caller's, so the new struct
freed it while the old one still called it. Now nothing frees it.

## Repro

`tests/fixtures/fnfield-getter-closure-not-taken` (leak-checked; `known-leak` until the fix):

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

## Resolution

Fixed 2026-12-13 without a per-function fact. The escape walk's field-read
check (`esc_alias_field_read`, `src/compiler/emit_core.c`) now also takes a
static call of a one-parameter function whose whole body reads a field of
that parameter (`esc_getter_call_read`, which looks at the callee's
definition). Such a call's value is that field of its argument, exactly as
`(.run a)` would read it, and the callee keeps nothing else. So `(H (get-run
a) 2)` makes `b` a struct alias of `a`, as `(H (.run a) 2)` already did, and
`(let [g (get-run a)] ..)` makes `g` a closure alias. `a`'s `let` frees the
closure when no alias outlives it. A getter result that leaves the `let`,
reaches a global or a lambda that escapes, or lives on in a struct that
outlives `a`, keeps it, as the direct field read does (those shapes leak, as
they do for `(.run a)`). Under `--enable=owned-containers` a `set!` of a
getter's result into a `^mut` global is still refused (TUR-E0719), as
before. The fixture's `known-leak` marker is gone: it runs clean on both flag
arms, on the JIT and under turi. Fixtures `fnfield-getter-call-read-freed`
(leak-checked, both flag arms; 1512 B in 63 allocations before, 0 now) and
`fnfield-getter-call-read-kept` (the value outlives `a`).
