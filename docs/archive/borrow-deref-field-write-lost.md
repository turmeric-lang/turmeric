# borrow-deref-field-write-lost

Severity: high (a silent miscompile: the compiled program and the
interpreter printed different answers). Resolved 2026-12-06.

Three gaps in using a record through a `&T` / `&mut T` parameter, found
while probing a realistic program (a task board passed as `&Board`) under
owned-containers-plan P5.

## Repro

```turmeric
(defstruct Acc [n : int hits : int])

(defn bump [a : &mut Acc] : int
  (do (set! (.hits @a) 3)
      (+ (.n @a) (.hits @a))))

(defn main [] : int
  (let [^mut a (Acc 7 0)]
    (println (bump &mut a))   ; 10 interpreted, 7 compiled
    (println (.hits a))       ; 3 interpreted, 0 compiled
    (bump &mut a)             ; error: cannot borrow `a` as mutable while it is already borrowed
    0))
```

## Causes and fixes

1. **The write landed in a copy** (`borrow-deref-field-write-lost`).
   `EX_DEREF` of a borrow always spilled `*((T *)a)` into a temporary, and
   `emit_set_field_stmt` wrote the field of that temporary. Under the
   lvalue request a field write's receiver (and a borrow's operand) already
   sets (`ctx->tl_lvalue`), the deref is now the place itself,
   `(*((T *)a))` (`src/compiler/emit_expr.c`, `EX_DEREF`). A write through a
   `&T` -- named or `@`-read, at any depth of `.field` -- is refused in
   `elab_set_field` (`src/compiler/elab_forms.c`): "cannot write through an
   immutable borrow". The bare `(set! (.f a) v)` on `a : &mut T`, which was
   refused as "not yet supported", is now the same write through the borrow.
2. **`(.f b)` on `b : &T` found no field** (`field-read-through-borrow-param`).
   The get-field path unwrapped the borrow to its target's bare kind, a
   def-less ADT, and fell through to method dispatch ("no typeclass method
   found for 'f'"). `elab_field_read_through_borrow`
   (`src/compiler/elab_typeclasses.c`) wraps the receiver in the deref the
   borrow's recorded `target_full` names when that record has the field.
3. **A borrow passed to a call lasted to the end of the scope**
   (`call-argument-borrow-outlives-the-call`). Borrows are recorded in the
   scope where they are taken; one taken in a call's arguments now ends when
   the call does (`elab_call`, `src/compiler/elab_call.c`), unless the result
   could hold it (`elab_type_may_hold_borrow`: a borrow, function, type
   variable, continuation, or a record with such a field). Borrows within one
   call are still checked against each other, and a `let`-held borrow is
   unchanged.

## Fixtures

`borrow-field-through-param` (both engines, flag on and off) and
`errors/borrow-field-write-through-immutable`. The borrow guide's "Borrow
Types" section states the rules.
