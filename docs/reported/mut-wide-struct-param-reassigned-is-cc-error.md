# A `^mut` wide struct parameter reassigned with `set!` is a cc error

**Severity: low (a C compile error, no wrong code; `^mut` parameters of a
struct wider than 16 bytes only).** Flag-independent, compiled path (`tur run`,
`tur build`; `tur jit` and `tur --interpret` run it). Filed 2026-12-04, found
executing owned-containers-plan P5 (a builder that hands its struct back).

## Repro

```turmeric
(defstruct W [a : int b : int c : int])

(defn f7 [^mut w : W] : W
  (do (set! w (W 7 7 7))
      w))

(defn main [] : int
  (println (. (f7 (W 1 2 3)) c))
  0)
```

`tur run`: `error: incompatible types when assigning to type 'const
tur_adt_W *' from type 'tur_adt_W'` at `w = __ps_N;`. The answer is `7`
(`tur jit` and `tur --interpret` print it).

## Root cause

Phase D passes a struct wider than 16 bytes as `const T *`
(`type_struct_pass_by_ptr`; the signature loop in `src/compiler/emit_fns.c`,
around the "Phase D: large structs use const T* ABI" comment, and
`emit_pbp_push` registering the parameter). Every read of the parameter goes
through the pointer, but a `set!` of the whole parameter assigns a by-value
`T` to it. A `^mut` parameter is the one case where the callee replaces the
value, so it needs a by-value local of its own.

The read side of the same ABI had three holes, closed 2026-12-04: a `do` or
`let` whose value is the parameter itself, and the literal-pattern `match`
arm (`bridge_control_value_to_byvalue_temp` and the `match_arm_pbp_deref` call
in `src/compiler/emit_expr.c`). `(defn f [w : W] : W (do (side) w))` was a cc
error there too.

## Fix directions

- Keep the `const T *` ABI at the call, and copy into a local at entry for a
  `^mut` parameter: name the C parameter `w__pbp`, declare `T w = *w__pbp;`
  first in the body, and do not register `w` in `pbp_param_ptrs`. The
  prototype and the self-TCO backedge spell the same name.
- Or pass a `^mut` wide parameter by value; the call sites decide the ABI from
  the argument's type (`type_struct_pass_by_ptr(args[i]->type)` in
  `emit_expr.c`), so they would have to ask the callee's parameter instead.
