# mut-glued-sum-local-set-leaks

> **Under `--enable=owned-sig`** (measured 2026-12-24; `owned-sig` replaces
> `owned-containers`, decided 2026-12-23): `tools/spike/reports/mut-glued-sum-local-set-leaks.0.tur` leaks 112 B with no flag, leaks 112 B with `owned-containers` and leaks 112 B with `owned-sig`. Of the 7 fixtures this report names, built with `owned-sig` and none of their own flags: 5 run clean, 2 leak. **Still open**: the change of flag does not close it. Run it again with
> `bash tools/spike/owned-reports.sh mut-glued-sum-local-set-leaks`; the table for every report is in
> [owned-signatures-spike-plan](../upcoming/owned-signatures-spike-plan.md), "Step 8, third part".

Severity: low (a leak, flag or no flag, never an early free). Narrowed
2026-12-06, 2026-12-10 and 2026-12-13; what is left is below.

A `^mut` local of a sum whose payload is a boxed struct -- `(Option Pos)`,
`(Result Pos E)`, a defdata over a plain struct -- leaked every payload box
it ever held once it was `set!`: the scope-exit free
(`let_binding_vsp_box_freeable`, `src/compiler/emit_expr.c`) declines a
reassigned local, because the escape walk counts a `set!` of the binding as
an escape (a reassigned owner would free whatever it holds last).  The
search loop every imperative program writes leaked one box a call:

```turmeric
(defstruct Pos [x : int y : int])
(defn find [k : int] : (Option Pos)
  (let [^mut out (None) ^mut i 0]
    (while (< i 5)
      (when (= i k) (set! out (Some (Pos i 9))))
      (set! i (+ i 1)))
    out))
```

## Fixed 2026-12-06

When every `set!` of the local stores a fresh sum (a constructor, or a call
of a producer stamped fresh) and nothing else keeps it, each `set!` frees
the box it replaces once the new value is in a temp (`emit_set_stmt`,
`src/compiler/emit_stmt.c`; the walk admits such a store through the
`g_esc_set_ok` hook, `vsp_mut_box_binding_escapes`), and:

- the scope frees the last one (`let_binding_vsp_mut_set_mode` 1), on the
  ordinary path and the tail-call path (`let_binding_push_scope_frees`);
- or the `let` hands the last one out as its value (mode 2), and the
  producer is stamped fresh (`fresh_let_binding_returned`,
  `src/compiler/elab_fns.c`), so its caller frees it -- `find` above.

Fixture `mut-glued-sum-local-set-frees-replaced` (leak-checked).

## Still leaking

1. A `set!` whose value is a call that is not fresh, `(set! out (same
   out))`, or has a tail that is not -- `(if c out (Some ...))` keeps the old
   value on one path.  (**Fixed 2026-12-10:** a value whose every tail is
   fresh -- `(set! out (match out (Some p) (Some (Pos (.x p) 1)) (None)
   (None)))`, an `if` or `do` of constructors -- now frees what it replaces:
   `vsp_value_tails_fresh`, `src/compiler/emit_expr.c`; fixture
   `mut-glued-sum-set-from-match-frees-replaced`, leak-checked.)
2. A local any use of which keeps it -- an alias `(let [q out] ...)`, a push
   into a container, a struct field, a capturing lambda: declined whole, as
   before (freeing the replaced box would free the alias).
3. ~~A function that performs an effect: the CPS emitter lowers its `let`s
   itself and never registers the local, so its stores free nothing.~~
   **Fixed 2026-12-13:** the entry boundary's reap list owns the boxes
   there, as it does for a sum-of-closures local.  When the init and every
   `set!` store a fresh sum and nothing keeps the local (the direct walk,
   with a `perform` no escape), the init's box is reaped where the `let`
   binds it and each store's new box is registered at the store
   (`emit_let_binding_vsp_mut_reapable`, `src/compiler/emit_expr.c`; kind 3
   of the store registry, `emit_scp_set_reap_store`).  Nothing is freed
   before every resume has run.  The function's locals are registered before
   it renders (`emit_vsp_mut_reap_preregister`, from `emit_cps_ir_try_fn`),
   because an init that needs no box (`(None)`) never reaches the init's
   reap.  A perform-free inner `let` that the direct emitter lowers keeps
   its own frees: its registration shadows the reap entry.  Fixture
   `mut-glued-sum-local-set-cps-freed` (leak-checked; 4064 B in 254
   allocations before, 0 now).  A local handed out as the function's value,
   aliased, or stored from a value something else owns keeps its box, as on
   the direct path: `mut-glued-sum-local-set-cps-kept`.  A payload struct of
   closures is reaped through its glue when item 4's test passes with the
   reap's walk (`emit_let_binding_vsp_mut_reap_glue`): fixture
   `mut-glued-sum-local-closure-struct-cps-freed`, 5752 B in 270
   allocations before, 0 now.  A store that reuses the old value's closure
   reaps the boxes alone, as on the direct path (in the kept fixture).
4. A struct of closures as the payload: the box is freed without the
   struct's glue (`vsp_free_glue` stays off for a reassigned local), so the
   closures in it still leak.  (**Fixed 2026-12-13:** when the init and every
   stored value build their closures right there -- a closure literal or a
   named function, through `if` / `match` tails -- and no use of the local
   keeps them, each `set!` and the scope's free of the last box run the
   struct's glue (`let_binding_vsp_mut_glue`, the registration's
   `g_vsp_set_glue`); fixture `mut-glued-sum-local-closure-struct-freed`,
   216 B in 9 allocations before.  A store that reuses the old value's
   closure, a struct something keeps, and a local handed out (mode 2) still
   release the box alone, or nothing, as before:
   `mut-glued-sum-local-closure-struct-kept`.)

Found probing realistic programs under owned-containers-plan P7
(2026-12-06).
