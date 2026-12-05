# A constructor's struct-typed field takes an argument of any type

> **Resolved 2026-12-05.** A constructor's field kinds are carrier-erased, so
> the kind compare passed any word-sized value. `elab_call.c` now looks the
> constructor up and refuses a plain scalar, `cstr` or function value for a
> field whose type is a by-value product (`adt_is_byvalue_product`, not a
> recursive carrier wrapper): `(Box 5 4)` is TUR-E0001 "function 'Box' arg 1:
> expected Pos, got int", and `(Pt 5)` for `(defdata Sh (Pt Pos) ..)` the
> same. The root-cause guess about `ms_lenient` was wrong -- a direct
> constructor call does not set it. Fixture
> `errors/ctor-struct-field-arg-scalar`.

**Severity: medium (a C compiler error with no `.tur` diagnostic; garbage is
plausible where the C happens to compile).** Flag-independent. Found
2026-12-03 while executing owned-containers-plan P7, when a probe called a
three-field constructor with two arguments.

A constructor argument for a field whose type is a by-value struct is not
checked against that type. An `int`, or a partly applied constructor (a
closure), is accepted by `tur check`. The emitter then passes it to the
constructor's C function, which takes the struct by value, and `cc` refuses
it. A scalar field is checked: a `cstr` in an `int` field is TUR-E0001.

## Repro

```turmeric
(defstruct Pos [x : int y : int])
(defstruct Box [p : Pos n : int])
(defn main [] : int
  (println (.y (.p (Box 5 4))))         ; no diagnostic: an int for Pos
  (println (.y (.p (Box (Pos 3) 4))))   ; no diagnostic: (fn [int] : Pos) for Pos
  0)
```

`tur check` is silent. `tur run` fails in `cc`:

```
static tur_adt_Box ctor_Box_Box(tur_adt_Pos _0, int64_t _1) {
                                ~~~~~~~~~~~~^~
tur: cc invocation failed (status 256)
```

A function parameter of the same type is checked: `(f (Pos 1))` with
`(defn f [p : Pos] ...)` is TUR-E0001, "expected Pos, got (fn [int] : Pos)".
The `set!` of a global, `(set! b (Box (Pos 3) 4))`, is silent too.

## Root cause (not traced to the line)

The general argument check in `src/compiler/elab_call.c` (the `arg_ok`
computation that ends near line 11910) passes the argument. One candidate is
the `ms_lenient` relaxation at about line 11579: a defstruct's constructor call
is the make-struct rewrite of a non-parametric record, and "default
make-struct does no field typecheck", so a mismatched direct argument is
accepted. That would not explain why a `cstr` in an `int` field is still
refused, so the kind comparison for a `TY_ADT` field may be lenient as well.

## Fix directions

- Compare a struct-typed field's argument by full type identity, as a
  parameter of that type is compared, and keep `ms_lenient` for the
  `0`/NULL-into-a-pointer case it was written for.
- Expect fallout in stdlib or spices code that relies on passing a carrier
  word into a struct field. Run the suite and the spice suites.
