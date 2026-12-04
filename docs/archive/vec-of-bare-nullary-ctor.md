# `(vec-of (None) (Some 3))` is a `(Vec Option)`: refused, or an ICE

**Severity: medium (a refusal of an ordinary literal, and an internal compiler
error on the unannotated one).** Flag-independent, every engine. Found
2026-12-04 while probing owned-containers-plan P5 early returns over a
`(Vec (Option int))`. **RESOLVED 2026-12-04** (see Fix, below).

A nullary constructor of a parametric sum that nothing pins -- `(None)`,
`(Fail)` of `(defdata Res [a] (Fail) (Got a))` -- was built at the BARE sum,
`Option`, which says nothing about its parameter. `(none)` is `(Option A)`
and `(Err "x")` is `(Result A cstr)`, open in what they do not fix, and the
grounding machinery (a later push, a parameter, an `if` sibling) handles
those. Nothing grounded a bare sum, so whichever value came first decided:

```turmeric
(defn sum2 [xs : (Vec (Option int))] : int ...)

(sum2 (vec-of (None) (Some 3)))   ; error [TUR-E0001]: function 'sum2' arg 1:
                                  ; expected (Vec (Option int)), got (Vec Option)
(let [v [(None) (Some 3)]]        ; tur: internal error (ICE): a representation
  (vec-len v))                    ; decision disagrees with repr_of at binding.
                                  ; repr-shadow binding let-bind type=(Vec Option)

(let [w (vec-new)]
  (vec-push! w (None))            ; pinned w to (Vec Option)
  (vec-push! w (Some 4))
  (sum2 w))                       ; refused, as above

(let [x (None)
      y (if c x (Some 3))] ...)   ; if branches have mismatched types:
                                  ; then=Option else=(Option int)

(let [^mut best (None)]           ; the accumulator, refused outright:
  (set! best (Some i)) ...)       ; set!: value type (Option int) does not
                                  ; match binding type Option
```

`vec-of` (and so every `[...]` literal) binds its first element to a local
and hands it to `(vec-empty-like__ w)` as the element-type witness, so a
leading `(None)` made the whole vector a `(Vec Option)`. `(vec-of (Some 3)
(None))` worked.

## Root cause

Two independent defects:

- **Inference.** The nullary-constructor elaboration (`elab_call.c`, the
  "Parametric 0-arg constructor result-type inference" block) keeps the bare
  `TY_ADT` when no expected application pins it. A `let` of one, a push of
  one into a fresh `(vec-new)` (S4 forwarded the bare sum as concrete) and an
  `if` arm naming such a local were all stuck at it.
- **The ICE.** `adt_app_type_arg_is_concrete` (`types.c`) refuses a bare
  parametric sum as an argument, so a `(Vec Option)` let binder is the int64
  carrier; `repr_of` answered heap-ptr for it, because
  `repr_app_mentions_erased_arg` looked only for type variables. Any
  `(Vec Option)` local hit it -- `(let [w (vec-new)] (vec-push! w (None))
  (vec-len w))` included.

## Fix

- `repr_app_mentions_erased_arg` counts a bare parametric sum argument as
  erased, as `adt_app_type_arg_is_concrete` already did.
- An unannotated `let` bound to such a constructor gives it the open
  application, `(Option A)` with each `A` an open slot (`elab_forms.c`,
  `elab_open_app_of_adt`). The local is then a return-only generic call's,
  which a later push, argument or `set!` grounds (`ng_open_poly_local`,
  `elab_ground_open_poly_local`), retyping the constructor before it is
  emitted -- the accumulator's `set!` included.
- A bare nullary constructor at a type-variable parameter takes an open
  application the siblings give it (`(vec-of (None) (None))`'s second
  element), as it already took a grounded one.
- S4 forwards a pushed bare nullary constructor as the open application, so
  a fresh `(vec-new)` stays open until `(vec-push! w (Some 4))` grounds it.
- A call whose expected RESULT grounds a parameter at which an open local is
  passed grounds the local (`(let [a : (Vec (Option int)) (vec-of (None)
  (None))] ...)`, through `vec-empty-like__`).
- An `if` arm naming an open local beside a grounded sibling grounds it
  (`if_ground_open_local_arm`).

Fixtures `vec-of-bare-nullary-ctor` and, under `--enable=owned-containers`
with the leak check, `owned-vec-of-bare-nullary-ctor`.

## Still open

- A vector of nothing but unpinned elements handed straight to a typed
  parameter, `(sum2 (vec-of (None) (None)))`, is refused as `(Vec (Option
  A))`; `(vec-of (none) (none))` always was. Bind it with an annotation.
- A `let` alias of such a local, `(let [x (None) y x] (opt y))`, is refused
  as `(Option A)`. It used to compile to invalid C (`int64_t` passed where
  `tur_adt_Option__int` was expected).
- `(vec-of (Err "x") (Ok 3))` is refused: two partial types, `(Result A
  cstr)` and `(Result int B)`, are not joined.
- Under `--enable=owned-containers`, a vector whose element stays an open sum
  -- `(vec-of (none) (none))`, `(vec-of (Err "x") (Err "y"))` -- is not
  dropped (its storage and any element boxes leak, as without the flag).
