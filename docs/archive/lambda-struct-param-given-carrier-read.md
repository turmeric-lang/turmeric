# A let-bound lambda called with a struct got the wrong argument

**Severity: high (an incompatible-type cc error for one shape, undefined
behaviour -- a SEGV under ASan, a garbage read otherwise -- for the other).**
Flag-independent, compiled engines. Found 2026-12-04 probing
owned-containers-plan P7's function-value lend. **RESOLVED 2026-12-04**
(see Fix).

```turmeric
(defstruct P1 [x : int])
(defstruct P3 [x : int y : float z : int])

(let [ps (vec-new)
      q  (P3 1 2.5 3)
      h  (fn [p : P1] : int (+ 1 (.x p)))
      k  (fn [p : P3] : float (+ 0.25 (.y p)))]
  (vec-push! ps (P1 7))
  (h (vec-get ps 0))   ; cc error
  (k q))               ; SEGV under ASan
```

```text
error: incompatible type for argument 1 of '(int64_t (*)(tur_adt_P1))h'
    int64_t __ps_209 = (((int64_t (*)(tur_adt_P1))(intptr_t)h)(__ps_208));
```

A global callee, a capturing closure, or a read bound to a `let` first
all worked.

## Root cause

A call through a local bound to a captureless lambda (`emit_expr.c`, the
thin fn-pointer call) casts the pointer to a function type it spells from
the ARGUMENTS' types, and passes each argument as emitted. Two crossings
the lambda's own signature disagrees with went through unconverted:

- **An element read.** `(vec-get ps 0)` is typed `P1` but emitted as the
  carrier word, hoisted to an `int64_t` temp. The cast said `tur_adt_P1`,
  the value was a word: a cc error. A direct call unboxes it.
- **A wide struct.** A by-value aggregate over 16 bytes
  (`adt_byval_pass_by_ptr`) is a `const T *` parameter of the lifted
  lambda, `__fn_7(const tur_adt_P3 *)`, but the cast spelled `tur_adt_P3`
  and passed the struct by value. C accepted it; the callee read a pointer
  out of a register the call never set.

The path already read the lambda's recorded signature to bridge a carrier
slot (a parameter declared `A`), but only for a call head with
`closure_head_init`; a let-bound lambda has none.

## Fix

The call finds the lifted lambda through the binding's widen alias
(`widen_fn_alias`, which chains a let-bound lambda to its `__fn_N`) as
well, and reads each parameter's recorded C type. A `const T *` slot gets
the lambda's spelling, and the argument a pointer: the carrier word itself
(a wide aggregate's word is its box), `&local` for a by-value local of the
type, a pass-by-pointer parameter as it is, or the address of a spilled
temp. Any other slot whose argument is an aggregate emitted as the carrier
word is unboxed (`emit_carrier_bridge`, carrier to concrete) as a direct
call does.

Fixture `lambda-struct-param-given-carrier-read` (a narrow struct, a wide
one, a sum, each read out of a vector; the wide struct by local and by
literal).
