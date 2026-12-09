# A global of a move-only type passed by value is moved

> Status: resolved 2026-12-05 (a read never moves a global of a by-value
> struct or sum; see Resolution). Severity: medium (false refusal -- a
> correct program is TUR-E0005, no memory error). Flag-independent: on
> `main` with or without `--enable=owned-containers`. Filed 2026-12-05.

A global whose type is move-only -- a `defdata` or `defstruct` holding a
closure, or a struct of recursive sums -- handed by value to a function is
recorded as moved, so the next read of the global, or a `set!` of it, is
TUR-E0005. Nothing frees a global's value when a callee reads it (the callee
does not own it: a global is never a caller's to give up), so the program is
correct; only the move check refuses it. (Under `--enable=owned-containers`, a global
*place* -- a `defdata` of containers, a struct of containers -- is already
lent rather than moved; see owned-containers-plan P7. This is the base
half, which every other move-only global still hits.)

## Repro

```turmeric
(defdata Ch (Link (fn [int] int) Ch) (End))
(def g : Ch (Link (fn [x : int] : int (+ x 1)) (End)))

(defn sum-ch [c : Ch x : int] : int
  (match c
    (Link f t) (+ (f x) (sum-ch t x))
    (End)      0))

(defn main [] : int
  (println (sum-ch g 5))
  (println (sum-ch g 6))   ;; TUR-E0005: binding 'g' was moved
  0)
```

The same with `(def ^mut g : H (On (fn ...)))` and a second `(use-h g 6)`,
or a `set!` of `g` after the call. A `let` of the global is the same move:
`(let [c g] (println (sum-ch c 5)))` and then `(sum-ch g 5)` is TUR-E0005
too, and so is a struct global of a Vec and a closure,
`(let [r reg] ((.on r) 1))` (found 2026-12-05). `(set! g h)` from another global of a
move-only struct type marks `h` moved the same way.

The mark is also **not scoped to the function that made it**: a global's
`Binding` is shared by every body, so a move in one `defn` refuses the
global's read in every function elaborated after it.

```turmeric
(defdata L (Cons int L) (Nil))
(def g : L (Cons 1 (Cons 2 (Nil))))
(defn len [c : L] : int (match c (Cons h t) (+ h (len t)) (Nil) 0))
(defn peek [] : int (len g))
(defn main [] : int
  (println (peek))
  (println (len g))   ;; TUR-E0005: binding 'g' was moved
  0)
```

The mark is no safety net either: `peek` itself may run any number of
times. Under `--enable=owned-containers` the case it seemed to guard -- a
callee that hands a part of its parameter to an owner -- is refused at the
call instead (TUR-E0719, `ov_binder_consumes_param`; fixture
`errors/owned-global-part-taken-by-callee`), since a function calling it
twice put the same part in the owner twice.

## Root cause

The move check treats every by-value argument of a move-only type as a move
of the binding it names, whatever kind of binding it is: `binding_mark_moved`
(`src/compiler/elab_core.c`) set `is_moved` on a global as on a
local, and `binding_check_not_moved` (`elab_core.c`) then reported the
next read. A `let` local moved into a callee is the callee's to drop; a
global is not -- it outlives every call, and its value is read, not
transferred. The E0201 message for a local used twice names `^borrow` as
the fix; E0005 for a global says nothing.

## Workaround

Take the parameter `^borrow`: `(defn sum-ch [^borrow c : Ch x : int] ...)`
reads the global twice with no error.

## Fix directions

1. A global named as a by-value argument of a move-only type is a lend
   when the callee only reads its parameter -- the inference that already
   decides a local's lend (`nonretain_ptr_param_mask`, used by
   `binding_mark_lent` in `src/compiler/elab_call.c`) -- and stays a move
   otherwise. **Not** "never mark a global moved": under
   `--enable=owned-containers` a callee that takes its parameter apart,
   `(defn grab [t : L] (match t (Cons xs r) (vec-push! keep xs) ..))`,
   consumes it, and `(grab h)` on a global `h` would hand `keep` a Vec the
   global still holds. That is refused at the call now (TUR-E0719), not by
   the move mark, which never covered a second call of the caller. A
   global place is lent this way under the flag already (P7: a struct
   global passed by value to a lending function).
2. Short of that, give the E0005 the same help E0201 gives for a local:
   take the parameter `^borrow`.

## Fixed beside it

`(set! g (Link f g))` -- a global its own new value consumes -- left the
global marked moved after the store, so the next read was TUR-E0005, where a
local's `set!` starts it over. Fixed 2026-12-05 in the `set!` elaboration
(`elab_forms.c`, `moved_before_set`); pinned by
`global-set-consumes-own-value`.

## Resolution

Fixed 2026-12-05, not by fix direction 1 (lend only to a reading callee)
but by its premise taken whole: `binding_mark_moved` and
`binding_mark_lent` (`src/compiler/elab_core.c`,
`binding_global_read_not_moved`) leave a global of a by-value struct or sum
(`TY_ADT`, `TY_STRUCT`, `TY_APP`) unmarked. A resource the type system
consumes -- a `^unique`, `^linear` or `^affine` binding or type -- keeps the
mark. The mark gave no safety, which the work checked before dropping it:

- The emitter's ownership provenance (`emit_own_binding_owned`,
  `emit_core.c`) never counts a global's value as owned. A `let` of the
  global drops no spine (`(let [c g] (len c))` emits no
  `drop_localowned_`), and a callee handed it owns no parameter: the
  whole-program fixed point turns the callee's `owned` bit off for an
  argument that is not owned. Both held with the mark gone, and held
  already for a function that read the global and ran twice, which the
  mark never covered.
- Under `--enable=owned-containers` a move of the global, a `let` of it or
  a part of it into an owner is refused (TUR-E0719: "a global, which keeps
  it", "bound to a global's value", "bound by a `match` on a global's
  value", `ov_binder_consumes_param`), and a `set!` from another global's
  value puts the place in leak mode rather than freeing what the other
  global holds.

Measured under ASan, compiled flag off and on, and `--interpret` (the same
output): the report's repros, a getter returning the global bound by a
`let` and called twice, `(set! r1 r2)` then a read of `r2` and a second
`set!` of `r1`, and a `let` alias of a `^mut` global held across the
global's own `set!` -- no ASan error anywhere; the leaks left are the
documented ones (flag off a `set!` frees nothing; a struct of closures
alone is not a place). Fixtures `global-move-only-read-twice` (flag off)
and `owned-global-place-read-twice` (flag on, leak-checked).
