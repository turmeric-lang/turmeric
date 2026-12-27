# A `^mut` struct holding a lambda, passed through a generic identity call, is freed twice

**Status: open.** Not started.

**Severity:** high (a heap-use-after-free with no flag and no `unsafe`, six
lines). Base compiler. Found 2026-12-23 by the ownership generator
(`tools/spike/owned-fuzz.py`, seed 34 program 188 of its second standing
run; run 61 of
[owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md)).

## Repro

```turmeric
(defstruct Hd [f : (fn [int] int) n : int])
(defn mkh [k : int] : Hd (Hd (fn [x : int] : int (+ x k)) k))
(defn ident [A] [x : A] : A x)
(defn case0 [] : int
  (let [^mut h8 : Hd (mkh 3)]
    (let [h14 : Hd (ident (ident h8))]
      0)))
(defn main [] : int
  (println (case0))
  0)
```

Built with `TUR_CC_FLAGS="-fsanitize=address ..."`: `heap-use-after-free` in
`tur_closure_drop`.

What was measured, each with no flag:

| Form | Result |
| --- | --- |
| `^mut h8`, `(ident (ident h8))`, as above | use of freed memory |
| the same inside a function that performs, under a `handle` | use of freed memory |
| `^mut h8`, one `(ident h8)`, inside a function that performs | use of freed memory |
| `h8` not `^mut`, `(ident (ident h8))`, inside a function that performs | clean |
| `^mut h8`, `(let [h14 : Hd h8] 0)` (no call), inside a function that performs | no error; leaks 24 B |

With `--enable=owned-sig` the first form is clean. The two forms inside a
function that performs still fail: that pass leaves a struct holding a
lambda to the base compiler in such a function
(`lambda_struct_in_effect_fn`, `src/compiler/elab_ownsig.c`).

## Root cause

Both locals are given the free of the one lambda. In the emitted C of the
form that performs:

```c
h14_17 = __ps_210;
__dk_reap_closure((tur_dkw)(h14_17).f);
...
__dk_reap_closure((tur_dkw)(h8_16).f);
```

`h14` is `h8`: `ident` hands its argument back. The base compiler reads the
call's value as a fresh struct, so `h14` is flagged to drop its function
fields (`drops_fn_fields` / `drops_fn_fields_reaped`; the reap is
`emit_fnfield_reap`, `src/compiler/emit_cps_ir.c`), and `h8` keeps its own
flag because it was only lent to the call. The non-`^mut` form is right, so
the "this call hands back its argument" answer (`call_hands_back_arg`) is
reached for an immutable local and not for a `^mut` one.

## Fix directions

- Make the `^mut` read reach the same "hands back its argument" answer as
  an immutable local's, so that one of the two names owns the fields.
- A fixture with the table above, opted into `tests/run-leak-check.sh`.
