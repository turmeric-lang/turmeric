# A `let`-bound `(vec-new)` put into a typed container does not take its type

**Severity: low (a spurious type error; an ascription works around it).**
Flag-independent. Found 2026-12-02 while executing owned-containers-plan P7 N
(containers of containers).

A `(vec-new)` bound by a `let` gets the type `(Vec A)` with `A` open. When
the only thing that fixes `A` is a later use of the local as an element of a
container whose type is known -- `(vec-push! g x)` with `g : (Vec (Vec int))`
-- the call is refused instead of unifying `A` with `int`. A use as a
container (`(vec-push! x 1)`) does fix it. `vec-set!` hits this with no
visible `let`: its macro binds the value to `__tur_sx__` before the call.

## Repro

```turmeric
(defn main [] : int
  (let [g : (Vec (Vec int)) (vec-new)
        x                   (vec-new)]
    (vec-push! g x)            ; error [TUR-E0001]: function 'vec-push!' arg 2:
                               ; expected (Vec int), got (Vec A)
    (println (vec-len g)))
  0)
```

The same through the macro:

```turmeric
(defn main [] : int
  (let [g : (Vec (Vec int)) (vec-new)]
    (vec-push! g (vec-of 1))
    (vec-set! g 0 (vec-new))   ; error [TUR-E0001]: function 'vec-set-o!' arg 3:
                               ; expected (Vec int), got (Vec A)
    (println (vec-len g)))
  0)
```

`(vec-push! g (vec-new))` -- the constructor written at the call -- works, and
so does `(vec-set! g 0 (:: (vec-new) (Vec int)))`.

## Root cause (not traced)

The `let` binding's type keeps the open variable from `vec-new`'s
instantiation, and a call that takes the local at a parameter whose type is
the variable's instantiation `(Vec int)` checks the argument against it
instead of unifying the open variable. A use where the local itself is the
container being instantiated (`(vec-push! x 1)`) does unify, so the gap is
specific to the local appearing inside another type's argument position.

## Fix directions

1. Unify an argument whose type still holds an open variable from a `let`
   binding's instantiation with the parameter type, as the constructor
   written at the call already is.
2. Narrower, for the macro shape: have `vec-set!` ascribe its value binding
   to the Vec's element type (`(:: ~val (tur-vec-elem-of __tur_sv__))`-style),
   which needs a way to name the element type in a macro.

## Resolved (checked 2026-12-10)

Both repros type-check and run (`1`, and `1`/`0` through `vec-set!`) on
both engines: [open-container-local-passed-before-push](open-container-local-passed-before-push.md)
grounds an open `(vec-new)` local at the parameter that takes it as a
value (`ng_open_poly_local` / `elab_ground_open_poly_local` in
`elab_call.c`), which covers `vec-set!`'s macro-bound `__tur_sx__` too.
Pinned by `tests/fixtures/vec-new-local-into-typed-container`.
