# A sum local whose payload is a struct that owns a closure leaks it

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/sum-local-of-closure-struct-leaks.0.tur` runs clean with no flag, runs clean with `owned-containers` and runs clean with `owned-sig`. Of the 14 fixtures this report names, built with `owned-sig` and none of their own flags: 9 run clean, 2 leak, 3 are refused. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh sum-local-of-closure-struct-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

**Severity: low (leak, one 16 B box and the closure per construction).**
Flag-independent, compiled path. Filed 2026-12-03, executing
owned-containers-plan P7.

> **Status 2026-12-05: mostly fixed.** A `let`-bound sum local built right
> there -- the repro below, the `(. h n)` read, guards, two matches, a named
> function as the closure, a multi-constructor sum -- drops at scope exit
> through the boxed struct's drop glue (`sum_bcs_walk` in `emit_expr.c`;
> fixtures `sum-local-of-closure-struct-freed`, and
> `sum-local-of-closure-struct-kept` for the copies that get out). Since the
> same day:
>
> - a match on a call, `(match (mk 3) (Full h) ((. h f) 5) ..)`, owns the sum
>   when every value the callee yields is such a sum built fresh
>   (`fn_returns_fresh_bcs`, through `if`/`let`/`match` arms and calls of such
>   functions; `elab_hoist_closure_sum_scrutinee` binds it to a local). Fixture
>   `sum-local-of-closure-struct-fresh-call`.
> - an `(Option Handler)` / `(Result Handler E)` local or fresh scrutinee
>   frees its payload box through the struct's glue rather than a bare `free`
>   (`g_vsp_free_glue`, `let_binding_vsp_glue`), so the closure goes too.
>   Fixtures `sum-local-of-closure-struct-option` and
>   `sum-local-of-closure-struct-option-kept` (struct passed on, stored in a
>   global, returned, its closure bound by a `let`: nothing freed early).
>
> **Fixed 2026-12-13: the same local in a performing function.** The CPS
> reap (`g_scp_reap_mode`) freed the `(Option Handler)` payload box with a
> plain `free` (reap kind 0), leaving the closure. It now registers the box
> with its drop glue instead (`emit_let_binding_vsp_glue_reapable`,
> `__dk_reap_glue_once`: a kind-5 block holding the glue and the box, once per
> box, so a multi-shot resume does not release it twice). Fixture
> `sum-local-of-closure-struct-option-performing` (one-shot, multi-shot, a
> perform inside the reading arm, a `Result`, a loop, and a struct stored into
> a global, which is kept): 2616 B in 108 allocations before, clean now.
>
> **Fixed 2026-12-13: a sum local whose init is an `if` / `match`** with a
> fresh sum in every tail, `(let [s (if c (Some (Handler ..)) (None))] ..)`.
> It leaked on either path, and not only this report's closure: the box gate
> (`emit_init_owns_fresh_sum`) took only a call, so a plain `(Option Pt)`
> built that way leaked its 16 B box too. The let's box gate now walks the
> tails the way a `set!`'s stored value is walked (`vsp_value_tails_fresh`),
> the glue gate the way a callee's body is (`bcs_tail_fresh`), and in a
> performing function the join the `if` lowers to names the `let`
> (`letcont.sum_let`), so its landing pad registers the reap. A tail that is
> a parameter or another local is not fresh and frees nothing, as before.
> Fixture `sum-local-built-by-if-freed` (1016 B in 62 allocations before).
>
> **Fixed 2026-12-14: an unascribed `(let [r (Ok (Handler ..))] ..)`** whose
> error type nothing fixes. It takes the erased carrier, a heap
> `tur_adt_Result` node with the struct boxed in it, and the carrier's scope
> drop (`let_binding_sum_box_freeable`) counted a `match` on the local as an
> escape -- so it leaked the node with ANY payload, `(let [r (Ok k)] (match r
> ..))` included (16 B), not only this report's closure. A copying match is a
> read now (`vsp_box_binding_escapes`): each binder copies a word of the node,
> or a struct payload whose box the drop frees, so the drop frees nothing a
> binder holds. The deep free runs the struct's glue under the same
> conditions as the by-value monomorph's (`let_binding_sum_box_glue`;
> `carrier_bcs_ok` lets the open `E` field through), so the closure goes too.
> Under `--enable=owned-containers` a sum holding a container keeps the old
> answer: it is a node the owned analysis frees in the arm that takes from it
> (`carrier_holds_container`). Fixture `unascribed-result-local-node-freed`
> (leak-checked, both arms): 12976 B in 760 allocations before.
>
> **Fixed 2026-12-14: a sum local whose init is a `match` over a call**,
> `(let [s (match (mk k) (Some p) (Some (Handler (fn ..) (.n p))) (None)
> (None))] ..)`, on either path. The elaborator binds the scrutinee, so the
> init is `(let [__sc_N (mk k)] (match __sc_N ..))`, and that `let` hid the
> fresh arms: the box gate (`vsp_value_tails_fresh`) read a `let` as not
> fresh, and in a performing function the CPS builder named the binding's
> `let` (`letraw.sum_let` / `letcont.sum_let`) only for an init that IS the
> `if` / `match` / `do` (`cps_ir.c`). Both look through the `let` now. The
> scrutinee's own box was already reaped. An arm that hands the scrutinee's
> struct on -- `(Some p)`, `(Some (Handler (.f p) 5))`, the scrutinee local
> itself -- shares its closure and is still declined (it leaks, but nothing is
> freed twice). Fixture `sum-local-match-init-over-call-freed` (leak-checked,
> both arms): 1600 B in 80 allocations before.
>
> Still leaking:
>
> - an `if` whose arm performs: it lowers to a heap join, which registers no
>   reap.
> - a `match` init whose arm re-wraps the scrutinee's struct (above).
> - a getter that hands the payload struct out, `(geth (mk 3))` returning
>   `h`: the sum's box and the struct's closure (40 B per call). An identity
>   that hands the sum back, `(idb (mk 2))`, the same. Both decline rather
>   than free (`generic-sum-closure-struct-payload-kept`).
> - such a sum as a field of a struct local (found 2026-12-31):
>   `(defstruct O3 [x : HB n : int])` with `(defdata HB (HH Holder) (HE))`,
>   `(let [x (HH (Holder (fn ..) 1)) w (O3 x 2)] (match (.x w) ..))`, and the
>   same with the sum written in place as the constructor's argument. The
>   sum's box and the lambda, 56 B per construction, with or without
>   `--enable=owned-sig`; the same sum as a `let` local alone is freed. The
>   struct's drop walks a field that is a sum of lambdas
>   (`struct_scp_let_freeable`), not one whose payload is a struct that
>   holds them. Repro: `tools/spike/probes/n785.tur`.
>
> **Fixed 2026-12-14: `(defdata Slot (Full Handler))` in a performing
> function.** The CPS backend evicted the function, so the program did not
> build. It builds now, and its fresh `let` local is reaped through the
> glue
> ([cps-sum-of-closure-struct-in-performing-fn-refused](../archive/cps-sum-of-closure-struct-in-performing-fn-refused.md);
> fixture `cps-sum-of-closure-struct-in-performing-fn`).
>
> **Fixed 2026-12-14: a generic defdata over such a struct**, `(defdata BoxF
> [A] (BF Fn1 A) (EF))`. It did not compile at all
> ([generic-sum-ctor-erased-struct-field-passed-unboxed](../archive/generic-sum-ctor-erased-struct-field-passed-unboxed.md)).
> Its monomorph now boxes the struct and drops it through the glue: a `let`
> local, a local lent to a reader, a temporary handed straight to one
> (`generic-sum-closure-struct-payload-freed`).

## Repro

```turmeric
(defstruct Handler [f : (fn [int] int) n : int])
(defdata Slot (Full Handler) (Empty))

(defn main [] : int
  (let [s (Full (Handler (fn [x : int] : int {x + 1}) 2))]
    (println (match s (Full h) ((. h f) 5) (Empty) 0)))
  0)
```

Prints 6, and ASan reports 40 B in 2 allocations: the 16 B box
`tur_region_alloc_or_malloc` makes for the Handler, and the closure's 24 B
fat box. `(match s (Full h) (. h n) (Empty) 0)` leaks the same, and an
`(Option Handler)` local leaks its closure (24 B). The same Handler in a
plain `let` -- `(let [h (Handler (fn ...) 2)] ((. h f) 5))` -- is
leak-free, and a `^mut` global of `Slot` frees both under
`--enable=owned-containers` (`owned-global-closure-struct-sums`).

## Root cause

A struct with a closure field `needs_drop_glue`, so a sum's constructor
field of it is boxed (`ctor_Slot_Full((int64_t)(intptr_t)__t208)`, the
CtorField's `drop_inner_def`). Nothing drops a sum local at scope exit: the
`let` emits no glue for `s`, so neither the box nor the struct's closure is
released. A plain struct local gets the owner glue (`closure-moved-into-struct`
and its relatives); the sum around it does not.

## Fix directions

1. Give a by-value sum local whose constructors carry a `drop_inner_def`
   field the drop a plain owner struct gets: at scope exit, switch on its
   tag, run the inner struct's glue on the box's contents and free the box --
   the shape `ov_csum_free_named` (`elab_owned.c`) already builds for a
   global's `set!`, with the same rule that a `match` binder of it is an
   alias, not a second owner.
2. The escape side is the struct owner's: a local that leaves its `let`
   (returned, stored, passed to a keeper) is not dropped there.

Kin: [sum-closure-payload-never-dropped](sum-closure-payload-never-dropped.md)
drops a closure that is itself a by-value sum local's payload; this is the
struct one level further in.
