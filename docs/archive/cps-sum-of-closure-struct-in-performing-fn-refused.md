# A performing function that handles a sum of a closure-owning struct is refused

**Severity: low-medium (false refusal, compile error).** Flag-independent,
compiled path. Filed 2026-12-14; also present on the compiler before that
day's changes.

> **RESOLVED 2026-12-14**, the day it was filed.
>
> - `byval_fnfield_only_product` (`emit_cps_ir.c`) admits a field that
>   boxes a struct whose only owning fields are closures: one more word of
>   the same borrowed bundle. It also admits a generic sum at plain scalar
>   arguments, `(BoxG int)`.
> - The `let` that binds such a sum fresh reaps its box through the struct's
>   glue, once per box. The non-generic sum goes through `sum_bcs_walk` under
>   `g_bcs_reap`, from `emit_sum_closure_payload_reap`. The generic monomorph
>   goes through the vsp glue reap.
> - Fixtures:
>   - `cps-sum-of-closure-struct-in-performing-fn` (leak-checked, both flag
>     arms; output identical to `tur --interpret`) covers a temporary after
>     the perform, a `let` across it, a perform in the reading arm, a
>     multi-shot handler, and a loop.
>   - `cps-sum-of-closure-struct-in-performing-fn-kept` covers a closure
>     handed out and called after the perform, which is declined.
>
> A move-only sum live across a `^multishot` perform is TUR-E0500, so a
> resume never meets a box an earlier resume released.

## Repro

```turmeric
(defstruct Fn1 [f : (fn [int] int) n : int])
(defdata BoxN (BN Fn1 int) (EN))
(defeffect Ask [] int)
(defn use [r : BoxN] : int
  (match r
    (BN h v) (+ ((. h f) 1) v)
    (EN)     0))
(defn perf [i : int] #fx{Ask} : int
  (+ (perform (Ask)) (use (BN (Fn1 (fn [x : int] : int (+ x i)) 2) 3))))
(defn main [] : int
  (println (handle (perf 4) (Ask [] c) (resume c 1)))   ; 9
  0)
```

`tur build` fails with `error: this effect operation has no lowering here`,
then `this handle has no lowering here` in `main`. `TUR_TRACE_EVICT=1`:

```
[EVICT] SIG-REJECT             eff=0 use
[EVICT] BODY-STRUCT-CORE       eff=1 perf
[EVICT] BODY-TAINT             eff=1 main
```

The same refusal occurs:

- with the call before the perform, `(let [a (use (BN ..))] (+ a (perform (Ask))))`;
- with the sum let-bound first;
- with a generic defdata, `(defdata BoxF [A] (BF Fn1 A) (EF))` at `(BoxF int)`;
- in a function that does not perform but contains the `handle` and makes the call.

These variants of the same call all build and print the right answer:

| Payload | Result |
| --- | --- |
| a plain struct, `(BN P2 int)` over `(defstruct P2 [a : int n : int])` | 8 |
| a bare closure, `(BN (fn [int] int) int)` | 9 |
| `(Option Fn1)` | 6 |
| the struct by value, `(use1 (Fn1 ..))` | 6 |

Workaround: make the call from a function that neither performs nor holds
a `handle`, e.g. `(defn drive2 [i : int] : int (use (BN ..)))`, and call
`drive2` from the performing function instead.

## Root cause (partly measured)

A constructor field holding a struct that itself needs drop glue (it owns a
closure) is stored as an erased carrier word with `drop_inner_def` set. The
owning sum then `needs_drop_glue` (elab_structs.c, the RF0 user-type branch
of the ctor-field resolution). So `use`'s parameter is an owning by-value
aggregate, which `fn_sig_ok` keeps out (`src/compiler/emit_cps_ir.c:3998`,
"an owning-field aggregate stays out"). That alone is harmless, because `use`
does not perform and runs on the direct path. But in `perf` the call's sum
argument is a `CA_VAR` atom that fails `atom_ok` / `slot_ok_t`
(`emit_cps_ir.c:653`), and `term_core_ok`, through `perform_body_ok` for the
continuation, refuses the function. `TUR_TRACE_CORE=1` names a `CT_PERFORM`
node. `(Option Fn1)` escapes this because its payload is a ros pointer box,
not an erased owning field.

## Fix directions (as filed)

- Admit the atom when it only flows into a direct (uncolored) call as a
  by-value argument: it never crosses the DK slot there. This is the
  adt-handle-result-as-call-arg-evicts relaxation (an aggregate atom passed
  raw or by address to a callee whose declared parameter spells the same C
  type), extended to a sum that needs drop glue.
- The scope drop of such a sum in a performing function then needs the reap
  twin (`emit_vsp_payload_reap_glue` already exists for the
  `(Option Handler)` shape).
