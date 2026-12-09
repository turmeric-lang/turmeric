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

### Follow-up: a parameter of concrete type

That fix covered a parameter that is a type variable grounded by the
call's other arguments. A parameter declared with a concrete type was still
refused:

```turmeric
(defn fill [v : (Vec int) n : int] : void ...)

(let [buf (vec-new)]
  (fill buf 3))       ; error [TUR-E0001]: function 'fill'
                      ; arg 1: expected (Vec int), got (Vec A)
```

The event bus in the next example was refused the same way, at
`(on bus ...)`, with "got (MutableMap K V)":

```turmeric
(defn on [bus : (MutableMap int (Vec (fn [int] int))) ev : int
          f : (fn [int] int)] : void ...)

(let [bus (mutmap-new)]
  (on bus 1 (fn [x : int] : int (+ x 1))))
```

A `set!` that stored a concrete container into a `^mut` local was refused
the same way:

```turmeric
(let [^mut out (vec-new)]
  (when (> n 2) (set! out (vec-of 7 8)))   ; error: set!: value type
  (vec-push! out n)                        ; (Vec int) does not match
  out)                                     ; binding type (Vec A)
```

The argument loop grounds a return-only generic call at such a parameter
(W2), but it did not ground a local bound to one, and `set!` grounded
nothing. Both now call `elab_ground_open_poly_local` (`elab_call.c`), which
applies the `ng_open_poly_local` test. When the local's type binds against
the parameter's type, or the stored value's (`call_collect_type_bindings`),
the binding and its initializer take that type, and so does the argument.

Fixtures `open-container-local-at-concrete-param` and, under the flag,
`owned-open-local-at-concrete-param`.
