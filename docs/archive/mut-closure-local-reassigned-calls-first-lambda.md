# mut-closure-local-reassigned-calls-first-lambda

> Status: resolved 2026-12-06. Fixture: `mut-closure-local-reassigned`.

Severity: medium (wrong answer, no diagnostic, flag-independent; the call
ran one lambda's code over another lambda's env).

## Repro

```turmeric
(defn main [] : int
  (let [k 5 ^mut g (fn [x : int] : int (+ x k))]
    (println (g 10))                              ; 15
    (set! g (fn [x : int] : int (+ x (* 2 k))))
    (println (g 10)))                             ; 20
  0)
```

`tur run` printed `15 15`; `tur --interpret` printed `15 20`. The same held
for a `^mut` bound to a closure a call returns (`(let [^mut h (adder 1)] ...
(set! h (muler 3)) (h 10))` gave `11` for `30`), and for a reassignment in a
loop, where the call textually before the `set!` runs after it on the next
iteration. A captureless lambda (no env) was not affected, since nothing
recorded a producing lambda for it.

## Root cause

`elab_let` (`src/compiler/elab_forms.c`) propagates closure metadata from a
binding's initializer: `closure_fn_binding` (the lifted lambda the value was
built from) or `returns_closure_fn_binding`. Every call through a binding
carrying it is a DIRECT call of that lambda's C function with the binding's
value as the env -- `__fn_5((void *)g, 10)`. For a `^mut` binding the value
can change, so after the `set!` the call passed the second lambda's env to
the first lambda's code. It printed the first lambda's answer only because
both envs happened to lay out `k` at the same offset.

## Fix

The metadata is not recorded for a `^mut` binding, so a call through one is a
fat dispatch through whatever the local holds, as for a parameter. The
`widen_fn_alias` beside it already excluded `^mut` for the same reason.
