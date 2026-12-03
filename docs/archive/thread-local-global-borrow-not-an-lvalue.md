# A borrow of a `^thread-local` global is not valid C

**Severity: medium (a C compile error for a well-typed program).**
Flag-independent. Found 2026-12-03 while executing owned-containers-plan P7
(the thread-exit probes for a `^thread-local` struct place). **RESOLVED
2026-12-03** (see Fix, below).

A `^thread-local` global has no C variable: every read goes through its
getter, `__tur_tl_get_X()`, which returns this thread's value. A borrow
of one, `(& h)` or `(& (. h xs))`, was emitted as `&` of that call --
`&__tur_tl_get_h_6()` -- and C refuses it: a function's return value is not
an lvalue. So passing a thread-local struct to a function that takes a
`(& Hub)` failed to compile, with or without any flag.

## Repro

```turmeric
(defstruct Hub [n : int xs : (Vec int)])
(def ^mut ^thread-local h : Hub (Hub 1 (vec-new)))
(defn peek [p : (& Hub)] : int (+ (. @p n) (vec-len (. @p xs))))
(defn main [] : int
  (vec-push! (. h xs) 4)
  (println (peek (& h)))   ; error: lvalue required as unary '&' operand
  0)
```

Under `--enable=owned-containers` the same shape is emitted on its own: a
struct place's `set!` reads an rc handle's, an `(Option Pos)`'s or a boxed
part's word through `(tur-owned-box-word (& (. g f)))`, so a `^thread-local`
struct place with one of those fields did not compile either.

## Fix

Each `^thread-local` global gets a third accessor beside its getter and
setter, `__tur_tl_ref_X()`, which runs the initializer on first touch as the
getter does and returns the address of this thread's slot
(`src/compiler/emit_module.c`). While the operand of a borrow is emitted,
`ctx->tl_lvalue` is set (`src/compiler/emit_expr.c`, `EX_BORROW_IMMUT` and
`EX_BORROW_MUT`), and `atom_var` spells a thread-local read in it
`(*__tur_tl_ref_X())` -- an lvalue (`src/compiler/emit_core.c`). The pointer
is good for as long as the thread lives, which outlasts any borrow its code
makes.

Fixture: `thread-local-global-borrow` (the interpreter prints the same).
