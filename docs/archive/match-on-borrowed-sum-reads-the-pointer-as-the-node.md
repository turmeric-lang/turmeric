# A `match` straight on a borrowed sum read the reference as the value

**Severity: high (a wrong answer, silently).** Flag-independent. Found
2026-12-03 while executing owned-containers-plan P7 (a struct global's sum
field lent by reference). **RESOLVED 2026-12-03** (see Fix, below).

A `match` whose scrutinee is a `(& T)` / `(&mut T)` of a sum -- the
parameter itself, not `@m` -- elaborated with the scrutinee's type patched
to the sum the patterns name, and nothing to read through the reference. The
emitter then took the reference word for the sum value. For a sum on the
int64 carrier (a defdata with a Vec in a constructor) that is the address of
the caller's word, read as the node: the tag came from the low word of the
pointer and the fields from whatever followed. gcc warned
(`-Warray-bounds`: "partly outside array bounds of 'int64_t[1]'"); the
program printed a wrong answer.

## Repro

```turmeric
(defdata Mode (Idle) (Drag (Vec int) int))
(defn size [m : (& Mode)] : int
  (match m
    (Drag v k) (+ (* 10 k) (vec-len v))
    (Idle)     0))
(defn main [] : int
  (let [x (Drag (vec-of 1 2) 3)]
    (println (size (& x))))   ; printed 0, not 32
  0)
```

`(match @m ...)` was right all along.

## Root cause

`elab_match` (src/compiler/elab_structs.c, the "infer the ADT from the first
constructor pattern" block) treats any scrutinee whose type is not an ADT as
an untyped value and patches its type to the inferred ADT. A borrow is not
an ADT, so it took that path, and the `EX_VAR` of the reference was matched
as if it were the sum.

## Fix

When the scrutinee is a `&T` / `&mut T` whose target is the inferred ADT,
`elab_match` wraps it in the `EX_DEREF` that `(@ m)` elaborates to, so both
engines read through it. Fixture `struct-field-carrier-sum-read` (the
`by-ref` and `area` cases).
