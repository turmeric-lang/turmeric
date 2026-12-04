# A `(vec-new)` local passed as a value before its own push is refused

**Severity: medium (a spurious type error in ordinary accumulator code; an
annotation on the local works around it).** Flag-independent, every engine.
Found 2026-12-04 while probing owned-containers-plan P5 with a word splitter.
**RESOLVED 2026-12-04** (see Fix, below).

An unannotated `(vec-new)` local is typed `(Vec A)` with `A` open until a
push pins it. When the first use in the text hands the local to an owner
whose type is already known -- `(vec-push! out cur)` with
`out : (Vec (Vec int))` -- the argument check compared the open `(Vec A)`
with the grounded `(Vec int)` and refused it, though the empty container
inhabits `(Vec int)` and the later `(vec-push! cur ch)` agrees.

## Repro

```turmeric
(defn split-words [s : (Vec int)] : (Vec (Vec int))
  (let [out      (vec-new)
        ^mut cur (vec-new)
        ^mut i   0]
    (while (< i (vec-len s))
      (let [ch (vec-get s i)]
        (if (= ch 0)
          (when (> (vec-len cur) 0)
            (vec-push! out cur)     ; error [TUR-E0001]: function 'vec-push!'
            (set! cur (vec-new)))   ; arg 2: expected (Vec int), got (Vec A)
          (vec-push! cur ch)))
      (set! i (+ i 1)))
    out))
```

`(mutmap-set! m (hash j) j cur)` refused the same way. Before
[let-init-takes-enclosing-expected-type](let-init-takes-enclosing-expected-type.md)
the local had taken the function's result type instead, and the message
read `expected (Vec int), got (Vec (Vec int))`.

## Root cause

S4 (`elab_call.c`, "vec-new + vec-push! forward element inference") pins an
open local at the RECEIVER slot of a call from a sibling argument at a bare
type-variable slot -- `(vec-push! rs 10)` makes `rs : (Vec int)`. The
converse was missing: an open local at the VALUE slot, whose parameter the
receiver grounds. The argument loop already grounds a return-only generic
CALL in that position (W2, `ng_ground_nullary_arg`) and a let-bound bare
nullary constructor (`ng_bare_nullary_local`), but not a local bound to a
return-only generic call.

## Fix

`ng_open_poly_local` recognises the local: not a parameter or global, its
initializer a return-only generic call (`w2_arg_is_free_poly_call`), its
type an application still naming a variable that the enclosing signature
does not quantify. When the siblings ground the parameter, the binding, its
initializer (recorded as the call's `abi_bindings`) and the argument take the
grounded type, as S4 retypes a receiver. Fixtures
`open-container-local-passed-before-push` (a word splitter, a run grouper
into a `MutableMap`, a float row builder) and, under
`--enable=owned-containers`, `owned-open-local-passed-before-push`.
