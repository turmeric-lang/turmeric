# A let-generalized sum local ascribed to a monomorph is not bridged off the carrier

**Severity: low (cc refuses a correct program).** Flag-independent,
compiled path. Filed 2026-12-03, executing owned-containers-plan P7.

## Repro

```turmeric
(defstruct Pos [x : int y : int])
(defn main [] : int
  (let [loc (Err (Pos 3 5))
        r   (:: loc (Result (Vec int) Pos))]
    (println (match r (Ok v) (vec-len v) (Err p) (. p y))))
  0)
```

`tur --interpret` prints 5. `tur build` fails in cc:

```
error: invalid initializer
    tur_adt_Result__Vec__int__Pos r_6 = loc_5;
```

## Root cause

`loc`'s type keeps an unsolved type argument, `(Result A Pos)`, so it is
emitted on the erased int64 carrier (`ctor_Result_Err`, a malloc'd node).
The ascription instantiates it at `(Result (Vec int) Pos)`, a by-value
monomorph, and the let init assigns the carrier word to the aggregate
without the carrier->concrete bridge (`emit_core.c`) a call result gets.

Without the flag, `(set! g loc)` into a global of the concrete type is
refused instead ("set!: value type (Result A Pos) does not match binding
type"), as the interpreter refuses it. Under `--enable=owned-containers` a
sum place's `set!` binds its new value through an ascription,
`(:: loc T)`, which accepts it, and the program reaches cc with the error
above.

## Fix directions

1. Bridge at the ascription: when an `EX_ASCRIBE`'s operand is emitted on
   the int64 carrier and its target is a by-value monomorph, copy it out as
   the call-result hoist does (and take the box, as the owned-carrier mark
   does for a fresh one).
2. Or solve the local's type argument from the ascription's use (it is only
   used at the one instance), so it is emitted as the monomorph to begin
   with.
3. Either way, the sum place rewrite (`ov_optc_place_rewrite_set`,
   `elab_owned.c`) could avoid widening what `set!` accepts by ascribing only
   an operand whose type is already concrete.

## Fix (2026-12-10)

Direction 2. `::` (`elab_types.c`, beside `elab_ground_free_poly_call`,
which already did this for the call written inline) now grounds a LOCAL
bound to a return-only generic call -- `ng_open_poly_local`'s shape, which
`(Err (Pos 3 5))` is, its `A` named by no argument -- at the ascribed type
through `elab_ground_open_poly_local`. The local and its constructor are
then built at `(Result (Vec int) Pos)` and the ascription is a by-value
copy. Since the local's type is closed, a plain `(set! g loc)` into a
`(Result (Vec int) Pos)` global is accepted too, with or without the flag.
Fixture: `ascribed-open-sum-local-grounded` (also a float payload, 7.1).

Seen on the way, not changed: `(let [loc : T (Err ...) r loc] ...)` -- a
plain alias of a by-value sum whose payload is a boxed struct -- frees
neither name's box (16 B); the grounded ascription inherits that.
