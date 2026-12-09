# mut-borrow-param-handed-on-refused

Severity: medium (false refusals of ordinary code passing a `&mut`
parameter along, and one missing refusal). Resolved 2026-12-06.

Found while probing realistic programs (an evaluator threading `&mut Env`,
helpers over `&mut (Vec int)`) under owned-containers-plan P5.

## Repro

```turmeric
(defstruct Acc [n : int hits : int])

(defn rd [a : &Acc] : int (.hits a))

(defn bump! [a : &mut Acc] : int
  (do (set! (.hits a) (+ (.hits a) 1))
      (.hits a)))

(defn go [r : &mut Acc] : int
  (do (bump! r)       ; was: `r` moved here
      (bump! r)       ; was: use of moved value `r`
      (rd r)))        ; was: TUR-E0001, expected &Acc, got &mut Acc

(defn two [a : &mut Acc b : &Acc] : int (.hits b))
(defn bad [r : &mut Acc] : int (two r r))   ; was accepted
```

## Causes and fixes

1. **A `&mut T` was refused at a `&T` slot** (`mut-borrow-refused-at-immut-param`).
   The argument check compared kinds. It now reborrows: a `&mut T` argument at
   a `&T` parameter is retyped `&T` for the call, as Rust's `&*r`
   (`elab_call`, `src/compiler/elab_call.c`).
2. **A `&mut T` binding handed to a call was moved by it**
   (`mut-borrow-param-moved-by-a-call`). Move tracking poisoned it like any
   by-value argument. Handed to a `&T` or `&mut T` slot of a call whose result
   cannot hold a borrow (`elab_type_may_hold_borrow`), it is lent for the call
   and usable again after it.
3. **The same `&mut` twice in one call was accepted.** `(two r r)` with a
   `&mut` slot gave the callee two live borrows of one place. It is refused:
   "cannot borrow `r` as mutable while it is already borrowed", with a note at
   the first slot.
4. **An open container local could not be lent through a borrow**
   (`open-container-local-lent-by-borrow`). `^mut ns (vec-new)` passed as
   `&mut ns` to a `&mut (Vec cstr)` parameter was refused ("expected &mut (Vec
   cstr), got &mut (Vec A)"): the by-value argument grounds such a local at
   the parameter's type (`elab_ground_open_poly_local`), and a borrow of it
   now grounds it at the borrow's target.

## Fixtures

`borrow-mut-reborrow-repeated` (both engines), `errors/borrow-mut-twice-in-one-call`,
and `borrow-of-open-container-local` (both engines).
