# A hoisted constructor operand's Option/Result box leaked in a unit that declares an effect

**Severity: medium (a leak per constructor call; a global `def` that did not
compile).** Found 2026-12-03 while building owned-containers-plan P5's
by-value struct lend. Independent of `--enable=owned-containers`.
**RESOLVED 2026-12-03** (see Fix, below).

## Repro

```turmeric
(defeffect Ask [] : int)
(defstruct Game [n : int last : (Result int cstr)])
(def either : (Result (Vec int) (Vec int)) (Err (vec-of 1 2)))

(defn mk [k : int] : int
  (let [g (Game k (err "no"))]
    (match (. g last) (Ok v) v (Err e) k)))

(defn after [k : int] : int
  (let [a (perform (Ask))
        g (Game k (err "no"))]
    (+ a (match (. g last) (Ok v) v (Err e) k))))
```

Remove the `defeffect` and every box is freed. With it:

- each `(mk k)` leaked the 16-byte box `err` minted, and so did `after`,
  which the CPS emitter colors;
- the `def` failed in cc with an incompatible-types error: an `int64_t`
  given to the by-value `Result` global.

## Root cause

In a unit with a user `defeffect`, `elab_hoist_control_operands`
(elab_call.c) binds a constructor's call operands first, so a `perform`
among them runs before the constructor:
`(let [__ctlhoist_N (err "no")] (Game k __ctlhoist_N))`.

- **The leak.** emit_value marks a call's result temp as owning the carrier
  box an inline-C or fresh-sum callee minted. The carrier-to-concrete bridge
  frees a marked temp after copying the box out. The hoisting `let` copied
  the temp into its binder, and the constructor bridged the binder, which
  carried no mark. The CPS emitter's letraw and cps->direct letcall did the
  same with the hoisted binder.
- **The `def`.** elab_def aligns a sum constructor's open type with the
  declared application. It looked at the init expression, which was now the
  hoisting `let`, so the constructor kept `(Result A (Vec int))`. Its emitted
  temp was the int64 carrier, and that was assigned to the by-value global.

## Fix

- emit_expr.c's `let` moves the owned mark from the init temp to the hoist
  binder, and from the body's value to the `let`'s result.
- emit_cps_ir.c does the same for a hoist letraw and for a cps->direct
  letcall that binds a hoist binder. A letcall uses
  `emit_call_result_is_owned_carrier`, which is now factored out of
  emit_value. The mark moves only when the constructor's letraw follows in
  the same C function, with no resume point in between.
- elab_def retypes the constructor through the hoisting lets
  (`elab_let_is_ctl_hoist`).

Fixture: `effect-ctor-operand-hoist-box-freed` (leak-checked; the direct
path, a colored function, and a `perform` among the operands).
