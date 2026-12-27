# A constructor whose type an unannotated Vec fixes later is built erased, and its taken element leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/unannotated-vec-late-fixed-ctor-elements-leak.0.tur` leaks 88 B with no flag, leaks 32 B with `owned-containers` and leaks 32 B with `owned-sig`. Of the 1 fixture this report names, built with `owned-sig` and none of their own flags: 1 run clean. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh unannotated-vec-late-fixed-ctor-elements-leak`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

**Severity: low (a leak, 16 B per element; flag on or off).** Found
2026-12-16 while fixing
[take-of-nested-sum-element-box-leaks](../archive/take-of-nested-sum-element-box-leaks.md).

## Repro

```turmeric
(defn r3 [k : int] : int
  (let [v (vec-new)]
    (vec-push! v (ok k))
    (vec-push! v (err 7))
    (let [a (vec-pop! v)]
      (match a (Ok i) i (Err e) e))))
```

With `--enable=owned-containers`, both `tur_adt_Result` boxes leak: the one
taken and the one still in the Vec when it is dropped. The same with
`(vec-push! v (some (none)))` in an unannotated `(Vec (Option (Option int)))`,
and with `(ok (some k))`. Ascribing the Vec,
`(:: (vec-new) (Vec (Result int int)))`, makes all of them by-value and freed
(fixture `owned-take-nested-sum-element`). So does a constructor whose type
its arguments determine: `(some k)` and `(none)` in an unannotated
`(Vec (Option int))` do not leak.

## Root cause

`(ok k)` determines `T` from its argument but not `E`. At the call, `E` is
still a free type variable, so the call goes to the generic `ok`, which
returns the erased heap `tur_adt_Result *` (`ctor_Result_Ok` mallocs). `E` is
fixed only later, when `(err 7)` unifies the Vec's element type. By then the
call has already been emitted generic, and every reader of the element (the
take, the match) uses the erased form too. Nothing owns an erased heap sum
box: a take hands the pointer over (`emit_call_takes_boxed_elem` only marks a
by-value CE_BOX element), and the Vec's drop does not walk it.

Outside a Vec the same `(ok k)` is a type error at the first `match`
(`arm types are incompatible -- expected int, got tyvar`), so the Vec's
later unification is the only thing that makes the program typecheck.

## Fix directions

- Choose the constructor's specialization after the enclosing function's
  unification has settled (resolve the call's type arguments at emit time,
  as `emit_resolve_type` already does for other calls), so `(ok k)` becomes
  `ok__spec__int64_t_int64_t` and the element is by-value.
- Or give an erased heap sum taken out of a container an owner: mark the
  take's carrier and free the box after the reader, as the by-value element
  box is freed.
