# `set!` refuses a constructor with an open constructor inside it

> Status: resolved 2026-12-06. Fixture: `set-bang-nested-open-constructor`.

**Severity: low (a spurious type error; an ascription works around it).**
Flag-independent. Found 2026-12-03 while executing owned-containers-plan P7
(a generic recursive sum global). The nested twin of
[set-bang-open-constructor-refused](../archive/set-bang-open-constructor-refused.md).

`(set! o (Some (vec-new)))` with `o : (Option (Vec int))` is refused:
"set!: value type (Option (Vec A)) does not match binding type (Option (Vec
int))". The fix for the flat case pushes the binding's type onto
`e->expected_type`, which grounds the OUTER constructor -- `(vec-new)` alone,
`None` alone -- but a constructor infers its type arguments from its own
arguments first, and an argument that is itself an open constructor arrives
as `(Vec A)`. The expected-type rescue in the constructor path
(`src/compiler/elab_call.c`, the "arg binding collapsed to a bare TY_TYVAR"
block) only fills a type argument that is a bare variable at the top, so
`T := (Vec A)` stays open.

The same holds for a user generic defdata: `(set! s (Push (vec-new) s))` with
`s : (Stk (Vec int))` of `(defdata Stk [T] (Push T (Stk T)) (Empty))` is
refused, although the other argument, `s`, pins `T` to `(Vec int)`.

## Repro

```turmeric
(def ^mut o : (Option (Vec int)) (None))
(defn main [] : int
  (set! o (Some (vec-new)))   ; error: set!: value type (Option (Vec A))
                              ; does not match binding type (Option (Vec int))
  (println (match o (Some v) (vec-len v) (None) -1))
  0)
```

`(set! o (Some (:: (vec-new) (Vec int))))` and `(set! o (:: (Some (vec-new))
(Option (Vec int))))` work. An annotated `let`, `(let [o : (Option (Vec int))
(Some (vec-new))] ...)`, is accepted and runs: the local takes the
initializer's representation (the int64 carrier) rather than the
annotation's. Under `--enable=owned-containers` a sum place's `set!` is
rewritten through `(:: v T)`, so the compiled program is accepted with the
flag on, and `--interpret` (which skips that rewrite) still refuses it.

## Not the fix

Accepting the value when it is the binding's type with open positions and
nothing else different (`applied_type_conflict` clear) and wrapping it in an
`EX_ASCRIBE` to the binding's type compiles -- and prints garbage: `(Option
(Vec int))` is a niche option (the bare Vec pointer), the open value was
built as the boxed `ctor_Option_Some__Vec__struct`, and the ascription
assigns the box's word to the pointer slot. A global's representation is
fixed, so the value must be BUILT at the binding's type, not relabelled.
(Tried and reverted 2026-12-03.)

## Fix directions

1. In the constructor path, when the expected type names the same ADT and a
   type argument the fields gave is not ground -- `(Vec A)`, not just `A` --
   take the expected type's argument where it is ground and the field's
   agrees with it everywhere else, then elaborate the arguments with their
   field types as expected types, so the inner `(vec-new)` is built at
   `(Vec int)` too.
2. Also prefer a ground type argument from a later argument (`s : (Stk (Vec
   int))`) over an open one from an earlier argument (`(vec-new)`).

## Fix

Direction 1. `elab_call_fn_inner` (`src/compiler/elab_call.c`) checks, before
it elaborates a call's arguments, whether the callee is a constructor whose
ADT a ground expected type applies -- `(Option (Vec int))` for `Some`. If so,
each argument that is a form gets its field's type, instantiated from the
expected type's arguments, pushed as its own expected type when that type is
a ground application: `(vec-new)` is elaborated as `(:: (vec-new) (Vec
int))` would be, and the constructor then collects `(Vec int)` from it and
builds the niche option. A scalar field (`A := int`) pushes nothing, so
arithmetic is never retyped by context. Direction 2 follows from it: the
later argument `s` no longer has to outvote an open earlier one, because the
earlier one is no longer open.
