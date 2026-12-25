# A let-bound lambda inlined at its calls is dropped while a later lambda still captures it

> Status: resolved 2026-12-25 (found and fixed the same day).

**Severity:** medium (a cc error with no Turmeric diagnostic). Found
2026-12-25 writing a fixture for
[linear-value-borrowed-by-closure-outlives-its-consume](../reported/linear-value-borrowed-by-closure-outlives-its-consume.md);
it needs no linear value.

## Repro

```turmeric
(defn peek [h : int] : int (+ h 0))
(defn call0 [f : (fn [] int)] : int (f))
(defn passed [n : int] : int
  (let [k (fn [] : int (peek n))
        j (fn [] : int (k))]
    (call0 j)))
(defn main [] : int
  (println (passed 4))
  0)
```

`tur build` failed in cc: `error: 'k_14' undeclared (first use in this
function)`, at the fill of `j`'s env in `passed__cps`. `tur --interpret`
printed `4`. The same with `j` in an inner `let`, with the capturing lambda
written at the call (`(call0 (fn [] : int (k)))`), and with a partial
application in `k`'s place (`(add n)`). A `k` whose body is not one call of a
named function (`(fn [] : int (+ n 1))`) compiled, and so did calling `j`
directly.

## Root cause

`pap_register_let` (`src/passes/cps_ir.c`) inlines a let-bound partial
application at its calls: `(fn [] (peek n))` is `peek` applied to the capture
`n` (`pap_extract`), a call `(k)` becomes `(peek n)`, and the binding is
dropped (`pap_binding_inlined`). It asked two things first, both of the
let's body: that the local does not leave as a value
(`closure_binding_escapes`) and that every call of it is saturated
(`pap_calls_saturated`). A lambda that captures the local and only calls it
is neither -- the walk reads it as the calls it makes -- so the binding was
dropped while `j`'s env still copied it. A later init of the same `let` was
not asked at all.

The alias case below it already had the answer: `keep_binding`, set from
`let_var_captured`.

## Fix

The inlined partial application keeps its binding when a closure in a later
init or the body captures it (`let_var_captured`), or a later init uses it as
a value. Calls through it are rewritten as before. `keep_binding` is also set
on the local-closure record, which left it unset.

Pinned by `tests/fixtures/pap-inlined-let-binding-captured-by-later-init`
(leak-checked; sibling binding, inner `let`, lambda at the call, and the
called-only shape that still inlines) and
`tests/fixtures/pap-partial-application-captured-by-later-init`.

## Left over

A kept partial application's env has no owner on this path:
[kept-partial-application-env-captured-by-lambda-leaks](../reported/kept-partial-application-env-captured-by-lambda-leaks.md).
