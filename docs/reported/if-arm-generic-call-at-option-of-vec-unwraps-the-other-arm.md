# An `if` whose first arm is a generic call at `(Option (Vec int))` unwraps the other arm's `Some`

> Status: open. Found 2026-12-25 by the owned-sig generator
> (`tools/spike/owned-fuzz.py --seed 95`, program 42). It is the base
> compiler: the answer is wrong with no flag.

**Severity: high.** A silent wrong answer in compiled code. The
interpreter gives the right one.

## Repro

```turmeric
(defn ident [A] [x : A] : A x)
(defn optlen [o : (Option (Vec int))] : int
  (match o
    (Some v) (vec-len v)
    (None)   -1))
(defn show [c : int] : int
  (let [t : (Option (Vec int)) (if (> c 3)
                                 (ident (Some (vec-of 1)))
                                 (Some (vec-of 4 5)))]
    (println (optlen t))
    0))
(defn main [] : int
  (show 1))
```

`tur run` prints `-1`. `tur --interpret` prints `2`, which is right: the
condition is false, so `t` is `(Some [4 5])`.

| First arm | Second arm | Compiled | Interpreted |
| --- | --- | --- | --- |
| `(ident (Some (vec-of 1)))` | `(Some (vec-of 4 5))` | -1 | 2 |
| `(ident (:: (None) (Option (Vec int))))` | `(Some (vec-of 4 5))` | -1 | 2 |
| the same | `(:: (Some (vec-of 4 5)) (Option (Vec int)))` | -1 | 2 |
| `(:: (None) (Option (Vec int)))` (no call) | `(Some (vec-of 4))` | 1 | 1 |
| `(Some (vec-of 4 5))` | `(ident (:: (None) ..))`, taken | -1 | -1 |
| `(Some (vec-of 2))`, taken | `(ident (:: (None) (Option (Vec int))))` | -1 | 1 |

The last row is the mirror of the first: the generic call is the second
arm and is not taken, and the first arm's `Some` is the one unwrapped
(found 2026-12-26, generator seed 104, programs 47 and 142, both with a
`set!` of a global).

With `(Option int)` in place of `(Option (Vec int))` the answer is right.
Without the `if`, `(ident (Some (vec-of 4 5)))` is right too.
So is the same `if` as the body of a function declared to return
`(Option (Vec int))`. It takes an annotated `let` (above) or a `set!` of
a global of that type (the generated program) to go wrong.

## What the emitted C does

The join's temporary and the specialization of `ident` are both typed as
the vector, not the option, and the second arm is then converted to
match by taking the payload out of its `Some`:

```c
tur_adt_Vec__int * __t206;
if ((c_8) > (INT64_C(3))) {
    ...
    tur_adt_Vec__int * __ps_208 =
        (ident__spec__tur_adt_Vec__int___tur_adt_Vec__int__(__ps_207));
    __t206 = __ps_208;
} else {
    ...
    tur_adt_Vec__int * __ps_213 = (ctor_Option_Some__Vec__int(__t209));
    int64_t __t214 = (int64_t)(intptr_t)(__ps_213);
    __t206 = (__t214 ? (tur_adt_Vec__int *)(intptr_t)tur_opt_value_checked(__t214)
                     : (tur_adt_Vec__int *)0);
}
... optlen((tur_adt_Vec__int *)(intptr_t)(t_11)) ...
```

`optlen` then reads a bare vector as an option.

## Root cause

Not traced. The shape says the first arm's type came out as `(Vec int)`
(the type variable `A` solved to the payload, not to the option), and
the join then coerced the second arm from `(Option (Vec int))` to it.
Where to look: how a generic call's result type is read when the
expected type is `(Option T)` with `T` a pointer-shaped ADT, and the
option-to-payload coercion at a join (`tur_opt_value_checked`), which
`emit_carrier_bridge` writes (`src/compiler/emit_core.c:10910`): it is
asked to take the arm that is not the call from a carrier option to the
concrete type, and that arm is not a carrier.

## Fix directions

- The join of two arms should not unwrap an option to match the other
  arm when the expected type is the option.
- A fixture with the table above, compiled and interpreted.
