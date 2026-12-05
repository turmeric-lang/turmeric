# A global of a move-only type passed by value is moved

> Status: open. Severity: medium (false refusal -- a correct program is
> TUR-E0005, no memory error). Flag-independent: on `main` with or without
> `--enable=owned-containers`. Filed 2026-12-05.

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
or a `set!` of `g` after the call. `(set! g h)` from another global of a
move-only struct type marks `h` moved the same way.

## Root cause

The move check treats every by-value argument of a move-only type as a move
of the binding it names, whatever kind of binding it is: `binding_mark_moved`
(`src/compiler/elab_core.c:1753`) sets `is_moved` on a global as on a
local, and `binding_check_not_moved` (`elab_core.c:1798`) then reports the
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
   global still holds -- the move mark is what refuses that today (the
   second read of `h` is TUR-E0005). A global place is lent this way under
   the flag already (P7: a struct global passed by value to a lending
   function).
2. Short of that, give the E0005 the same help E0201 gives for a local:
   take the parameter `^borrow`.

## Fixed beside it

`(set! g (Link f g))` -- a global its own new value consumes -- left the
global marked moved after the store, so the next read was TUR-E0005, where a
local's `set!` starts it over. Fixed 2026-12-05 in the `set!` elaboration
(`elab_forms.c`, `moved_before_set`); pinned by
`global-set-consumes-own-value`.
