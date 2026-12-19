# A partial application of a generic function types its result as `int`

**Severity:** medium (wrong output, no flags needed; the compiled and
interpreted engines disagree). Found 2026-12-18 writing attacks for the
owned-sig spike.

## Repro

```turmeric
(defn main [] : int
  (let [w (vec-of 7.1 3.25)
        h (vec-get w)]
    (println (h 0)))
  0)
```

`tur run` prints `4619679907765970534`, the bits of 7.1 read as an integer.
`tur --interpret` prints `7.1`. `(+ (h 0) 0.5)` is rejected by the type checker
(TUR-E0042: '+' arg 2 is float, expected int), and over `(vec-of "a" "b")` a
pointer is printed as a number.

## Root cause

The partial application is built from the callee's generic signature
(`elab_call.c`, the `__pap` thunk, around line 9050). The thunk's body type is
`type_from_kind(result_kind)` of the open signature, and its captured argument
(`__papc`) is typed from the parameter's full type with the type variables
left open: for `vec-get` the body is a bare type variable and the capture is
`(? ?)`. Nothing unifies the signature with the arguments that were supplied,
so the closure's type is `(fn [int] : A)`. A call of it then reads its result
as the int carrier.

## Fix directions

Unify the callee's signature with the supplied arguments' types, as a saturated
call does, and type the thunk's body, its captures and the closure's result
from the instantiation. The owned-sig spike works around the capture's type
(`papc_tracked`, `lam_ret_word` in `elab_ownsig.c`), and could drop that once
the types are right.
