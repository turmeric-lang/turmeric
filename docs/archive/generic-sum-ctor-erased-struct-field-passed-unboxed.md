# A generic sum over a closure-owning struct did not compile

**Severity: medium (compile error on valid code).** Flag-independent.
Found and fixed 2026-12-14.

## Repro

```turmeric
(defstruct Fn1 [f : (fn [int] int) n : int])
(defdata BoxF [A] (BF Fn1 A) (EF))
(defn usef [r : (BoxF int)] : int
  (match r
    (BF h v) (+ ((. h f) 1) v)
    (EF)     0))
(defn main [] : int
  (println (usef (BF (Fn1 (fn [x : int] : int (+ x 1)) 2) 3)))   ; 5
  0)
```

cc failed with `incompatible type for argument 1 of 'ctor_BoxF_BF__int'`.
Every construction failed: a let-bound struct or sum, a capturing or
non-capturing lambda, and both flag arms. The non-generic
`(defdata BoxN (BN Fn1 int) (EN))` built.

In a file with effects it showed up first as an eviction instead. A
non-performing caller evicted `BODY-STRUCT-CORE` on the direct emitter's
cc error, and a performing caller as
[cps-sum-of-closure-struct-in-performing-fn-refused](../reported/cps-sum-of-closure-struct-in-performing-fn-refused.md)
describes. That report remains open.

## Root cause

`Fn1` owns a closure, so it needs drop glue. A constructor field naming it
is stored as an erased carrier word: `full_type` NULL, `erased_adt` and
`drop_inner_def` the struct (elab_structs.c, the RF0 user-type branch). The
monomorph constructor therefore takes `int64_t _0`. The call site boxes a
by-value argument for such a slot only for the plain carrier constructor
(`!suffix`, emit_expr.c, the CONV-S1/B3 field-store crossing). The
monomorph's call passed the `tur_adt_Fn1` aggregate straight through.

## Fix

- **Constructor call.** The box also fires for a monomorph constructor's
  field that is erased this way (`erased_mono_field`).
- **Drop.** The box, and the closures in it, are released the way the
  `(Option Handler)` ros box is:
  - `vsp_erased_bcs_field` lets the payload walk, `vsp_bcs_ok` and
    `carrier_bcs_ok` count the field and pick `drop_glue_tur_adt_Fn1`.
  - `ov_vsp_bcs_sum` admits the type, so a fresh temporary argument is
    bound by `elab_call_bind_csum_args`.
  - A `let` local lent to a non-retaining callee no longer counts as an
    escape when its payload is such a struct (`g_esc_vsp_plain`); whether a
    use keeps the closures is still asked by `sum_closure_local_confined`.

Fixtures:

- `generic-sum-closure-struct-payload-freed` (leak-checked) and
  `generic-sum-closure-struct-payload-kept`.
- Both print what their non-generic twins print, under ASan with no
  errors. The kept shapes leak exactly what the twin leaks.
